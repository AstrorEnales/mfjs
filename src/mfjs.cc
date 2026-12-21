// The implementation of mfjs.h on SpiderMonkey's JSAPI. See the header for the contract.

#include "mfjs.h"

#include <jsapi.h>
#include <jsfriendapi.h>
#include <js/Array.h>
#include <js/BigInt.h>
#include <js/CallAndConstruct.h>
#include <js/CompilationAndEvaluation.h>
#include <js/ContextOptions.h>
#include <js/Conversions.h>
#include <js/Exception.h>
#include <js/GCAPI.h>
#include <js/Initialization.h>
#include <js/Object.h>
#include <js/RealmOptions.h>
#include <js/SourceText.h>
#include <js/Stack.h>
#include <js/String.h>
#include <js/experimental/TypedData.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if !defined(_WIN32)
#  include <pthread.h>
#else
extern "C" __declspec(dllimport) void __stdcall GetCurrentThreadStackLimits(unsigned long long *low,
                                                                            unsigned long long *high);
#endif

static_assert(sizeof(mfjs_value) == 16, "bindings lay this struct out by hand");

// A handle: a JS object the host holds. Not a JS::PersistentRooted, which SpiderMonkey
// traces in every nursery collection: with many objects held, each of those would walk them
// all. A JS::Heap is traced by traceRoots in major collections only; a nursery collection
// finds the handles that point into the nursery through the store buffer.
struct mfjs_object {
  JS::Heap<JSObject *> object;
  mfjs_object *previous = nullptr;
  mfjs_object *next = nullptr;
};

namespace {

// Memory for the strings and arrays handed to the host. Allocations stay where they are and
// are dropped by rewinding to an earlier mark.
class Arena {
public:
  struct Mark {
    size_t chunk = 0;
    size_t used = 0;
  };

  Mark mark() const {
    return position;
  }

  void rewind(Mark mark) {
    position = mark;
    if (mark.chunk == 0 && mark.used == 0 && chunks.size() > 1) {
      chunks.resize(1);
    }
  }

  template<typename T>
  T *allocate(size_t count) {
    size_t size = (count * sizeof(T) + 7) & ~size_t(7);
    while (position.chunk < chunks.size() && position.used + size > chunks[position.chunk].size) {
      position.chunk++;
      position.used = 0;
    }
    if (position.chunk == chunks.size()) {
      size_t chunkSize = size > CHUNK ? size : CHUNK;
      chunks.push_back({std::unique_ptr<char[]>(new char[chunkSize]), chunkSize});
    }
    char *start = chunks[position.chunk].data.get() + position.used;
    position.used += size;
    return reinterpret_cast<T *>(start);
  }

private:
  static constexpr size_t CHUNK = 64 * 1024;

  struct Chunk {
    std::unique_ptr<char[]> data;
    size_t size;
  };

  std::vector<Chunk> chunks;
  Mark position;
};

// Arrays nested deeper than this reach the host as objects; a cyclic array is one.
constexpr int MAX_ARRAY_DEPTH = 32;

// Kept free below the JS stack limit, for the host's callbacks and the engine itself.
constexpr size_t STACK_RESERVE = 256 * 1024;

constexpr char HOST_ERROR[] = "hostError";

// Globals that scripts know from browsers and Node.js and SpiderMonkey does not have.
constexpr char PRELUDE[] = R"js((print) => {
  const text = (value) => {
    try {
      return String(value);
    } catch {
      return '[object]';
    }
  };
  const write = (isError) => (...values) => print(isError, values.map(text).join(' '));
  globalThis.console = {
    log: write(false), info: write(false), debug: write(false),
    warn: write(true), error: write(true), trace: write(true),
  };
  globalThis.atob = (base64) => {
    const bytes = Uint8Array.fromBase64(base64);
    const parts = [];
    for (let i = 0; i < bytes.length; i += 8192) {
      parts.push(String.fromCharCode.apply(null, bytes.subarray(i, i + 8192)));
    }
    return parts.join('');
  };
})js";

struct HostFunction {
  mfjs_engine *engine;
  int64_t id;
};

}  // namespace

struct mfjs_engine {
  mfjs_host host = {};
  JSContext *cx = nullptr;
  std::unique_ptr<JS::PersistentRootedObject> global;
  std::vector<JS::Heap<JS::PropertyKey>> keys;
  std::unordered_map<std::string, int32_t> keyOfName;

  mfjs_object *handles = nullptr;

  // Calls in progress, one for each callback that called back into the engine
  int depth = 0;
  Arena arena;
  // Below this mark lie the arguments of the callbacks in progress
  Arena::Mark base;

  // What the callback in progress gave to mfjs_return or mfjs_throw
  std::unique_ptr<JS::PersistentRootedValue> callbackResult;

  // Functions that run the callbacks of FinalizationRegistry objects, called after the next call
  std::vector<JS::Heap<JSObject *>> cleanups;

  // Ids of collected host functions, reported once no call is in progress
  std::vector<int64_t> collected;

  // Handles released on other threads, which only the owner may free
  std::mutex mutex;
  std::vector<mfjs_object *> released;

  std::string errorName, errorMessage, errorStack;
  mfjs_error_info error = {"", "", "", 0};
};

namespace {

// SpiderMonkey allows one context per thread
thread_local mfjs_engine *threadEngine = nullptr;

#if !defined(_WIN32)
// SpiderMonkey's helper threads must be gone before its static destructors run, also if a thread
// has ended without destroying its engine. Windows ends all other threads before it unloads
// libraries, so there is nothing to do there.
void shutDown() {
  if (threadEngine && threadEngine->depth == 0) {
    threadEngine->host = {}; // the host language may have shut down already
    mfjs_destroy(threadEngine);
  }
  JS_ShutDown();
}
#endif

mfjs_engine *engineOf(JSContext *cx) {
  return static_cast<mfjs_engine *>(JS_GetContextPrivate(cx));
}

// ---- Handles ----

mfjs_object *hold(mfjs_engine *engine, JSObject *object) {
  auto *handle = new mfjs_object;
  handle->object = object;
  handle->next = engine->handles;
  if (engine->handles) {
    engine->handles->previous = handle;
  }
  engine->handles = handle;
  return handle;
}

void freeHandle(mfjs_engine *engine, mfjs_object *handle) {
  if (handle->previous) {
    handle->previous->next = handle->next;
  } else {
    engine->handles = handle->next;
  }
  if (handle->next) {
    handle->next->previous = handle->previous;
  }
  delete handle;
}

void freeReleasedHandles(mfjs_engine *engine) {
  std::vector<mfjs_object *> released;
  {
    std::lock_guard<std::mutex> lock(engine->mutex);
    released.swap(engine->released);
  }
  for (mfjs_object *handle : released) {
    freeHandle(engine, handle);
  }
}

void traceRoots(JSTracer *trc, void *data) {
  auto *engine = static_cast<mfjs_engine *>(data);
  for (mfjs_object *handle = engine->handles; handle; handle = handle->next) {
    JS::TraceEdge(trc, &handle->object, "mfjs handle");
  }
  for (JS::Heap<JS::PropertyKey> &key : engine->keys) {
    JS::TraceEdge(trc, &key, "mfjs key");
  }
  for (JS::Heap<JSObject *> &cleanup : engine->cleanups) {
    JS::TraceEdge(trc, &cleanup, "mfjs cleanup");
  }
}

// ---- Host functions ----

// Held by each host function's JS function, so that its collection reports the function's.
void finalizeHolder(JS::GCContext *, JSObject *object) {
  JS::Value slot = JS::GetReservedSlot(object, 0);
  if (slot.isUndefined()) {
    return;
  }
  auto *function = static_cast<HostFunction *>(slot.toPrivate());
  function->engine->collected.push_back(function->id);
  delete function;
}

constexpr JSClassOps HOLDER_OPS = {
  nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, finalizeHolder, nullptr, nullptr, nullptr,
};
constexpr JSClass HOLDER_CLASS = {
  "HostFunction", JSCLASS_HAS_RESERVED_SLOTS(1) | JSCLASS_FOREGROUND_FINALIZE, &HOLDER_OPS,
};

bool callHost(JSContext *cx, unsigned argc, JS::Value *vp);

bool newHostFunction(JSContext *cx, int64_t id, JS::MutableHandleValue result) {
  JS::RootedObject holder(cx, JS_NewObject(cx, &HOLDER_CLASS));
  if (!holder) {
    return false;
  }
  JS::SetReservedSlot(holder, 0, JS::PrivateValue(new HostFunction{engineOf(cx), id}));
  JSFunction *function = js::NewFunctionWithReserved(cx, callHost, 0, 0, "hostFunction");
  if (!function) {
    return false;
  }
  JSObject *object = JS_GetFunctionObject(function);
  js::SetFunctionNativeReserved(object, 0, JS::ObjectValue(*holder));
  result.setObject(*object);
  return true;
}

// ---- Values ----

bool toJs(JSContext *cx, const mfjs_value &value, JS::MutableHandleValue result) {
  switch (value.kind) {
    case MFJS_UNDEFINED:
      result.setUndefined();
      return true;
    case MFJS_NULL:
      result.setNull();
      return true;
    case MFJS_BOOLEAN:
      result.setBoolean(value.as.boolean != 0);
      return true;
    case MFJS_NUMBER:
      // Another NaN's bits could read as a pointer
      result.set(JS::NumberValue(JS::CanonicalizeNaN(value.as.number)));
      return true;
    case MFJS_BIGINT: {
      JS::BigInt *integer = JS::SimpleStringToBigInt(
        cx, mozilla::Span(static_cast<const char *>(value.as.data), value.length), 10);
      if (!integer) {
        return false;
      }
      result.setBigInt(integer);
      return true;
    }
    case MFJS_LATIN1:
    case MFJS_UTF16:
    case MFJS_UTF8: {
      JSString *string;
      if (value.kind == MFJS_LATIN1) {
        string = JS_NewStringCopyN(cx, static_cast<const char *>(value.as.data), value.length);
      } else if (value.kind == MFJS_UTF16) {
        string = JS_NewUCStringCopyN(cx, static_cast<const char16_t *>(value.as.data), value.length);
      } else {
        string = JS_NewStringCopyUTF8N(cx, JS::UTF8Chars(static_cast<const char *>(value.as.data), value.length));
      }
      if (!string) {
        return false;
      }
      result.setString(string);
      return true;
    }
    case MFJS_OBJECT:
    case MFJS_FUNCTION:
      result.setObject(*value.as.object->object.get());
      return true;
    case MFJS_ARRAY: {
      JS::RootedVector<JS::Value> items(cx);
      if (!items.resize(value.length)) {
        return false;
      }
      for (int32_t i = 0; i < value.length; i++) {
        if (!toJs(cx, value.as.items[i], items[i])) {
          return false;
        }
      }
      JSObject *array = JS::NewArrayObject(cx, items);
      if (!array) {
        return false;
      }
      result.setObject(*array);
      return true;
    }
    case MFJS_CALLBACK:
      return newHostFunction(cx, value.as.callback, result);
    case MFJS_RECORD: {
      JS::RootedObject object(cx, JS_NewPlainObject(cx));
      if (!object) {
        return false;
      }
      JS::RootedValue name(cx);
      JS::RootedValue item(cx);
      JS::RootedId id(cx);
      for (int32_t i = 0; i + 1 < value.length; i += 2) {
        if (!toJs(cx, value.as.items[i], &name) || !JS_ValueToId(cx, name, &id) ||
            !toJs(cx, value.as.items[i + 1], &item) ||
            !JS_DefinePropertyById(cx, object, id, item, JSPROP_ENUMERATE)) {
          return false;
        }
      }
      result.setObject(*object);
      return true;
    }
    default:
      JS_ReportErrorUTF8(cx, "mfjs: a value of unknown kind %d", value.kind);
      return false;
  }
}

bool stringToHost(JSContext *cx, JSString *string, mfjs_value *result) {
  JSLinearString *linear = JS_EnsureLinearString(cx, string);
  if (!linear) {
    return false;
  }
  Arena &arena = engineOf(cx)->arena;
  size_t length = JS::GetLinearStringLength(linear);
  JS::AutoCheckCannotGC nogc(cx);
  result->length = static_cast<int32_t>(length);
  if (JS::LinearStringHasLatin1Chars(linear)) {
    char *text = arena.allocate<char>(length);
    memcpy(text, JS::GetLatin1LinearStringChars(nogc, linear), length);
    result->kind = MFJS_LATIN1;
    result->as.data = text;
  } else {
    char16_t *text = arena.allocate<char16_t>(length);
    memcpy(text, JS::GetTwoByteLinearStringChars(nogc, linear), length * sizeof(char16_t));
    result->kind = MFJS_UTF16;
    result->as.data = text;
  }
  return true;
}

// The kind for a typed array, or MFJS_OBJECT for one without, such as Float16Array.
mfjs_kind kindOfTypedArray(JSObject *object) {
  switch (JS_GetArrayBufferViewType(object)) {
    case JS::Scalar::Int8:
      return MFJS_INT8S;
    case JS::Scalar::Uint8:
    case JS::Scalar::Uint8Clamped:
      return MFJS_UINT8S;
    case JS::Scalar::Int16:
      return MFJS_INT16S;
    case JS::Scalar::Uint16:
      return MFJS_UINT16S;
    case JS::Scalar::Int32:
      return MFJS_INT32S;
    case JS::Scalar::Uint32:
      return MFJS_UINT32S;
    case JS::Scalar::BigInt64:
      return MFJS_INT64S;
    case JS::Scalar::BigUint64:
      return MFJS_UINT64S;
    case JS::Scalar::Float32:
      return MFJS_FLOAT32S;
    case JS::Scalar::Float64:
      return MFJS_FLOAT64S;
    default:
      return MFJS_OBJECT;
  }
}

// Give back the handles in values the host will not see after all.
void dropHandles(mfjs_engine *engine, const mfjs_value *values, int32_t count) {
  for (int32_t i = 0; i < count; i++) {
    if (values[i].kind == MFJS_OBJECT || values[i].kind == MFJS_FUNCTION) {
      freeHandle(engine, values[i].as.object);
    } else if (values[i].kind == MFJS_ARRAY) {
      dropHandles(engine, values[i].as.items, values[i].length);
    }
  }
}

bool toHost(JSContext *cx, JS::HandleValue value, mfjs_value *result, int depth = 0) {
  mfjs_engine *engine = engineOf(cx);
  result->length = 0;
  result->as.callback = 0;
  if (value.isUndefined()) {
    result->kind = MFJS_UNDEFINED;
  } else if (value.isNull()) {
    result->kind = MFJS_NULL;
  } else if (value.isBoolean()) {
    result->kind = MFJS_BOOLEAN;
    result->as.boolean = value.toBoolean();
  } else if (value.isNumber()) {
    result->kind = MFJS_NUMBER;
    result->as.number = value.toNumber();
  } else if (value.isString()) {
    return stringToHost(cx, value.toString(), result);
  } else if (value.isBigInt()) {
    JS::Rooted<JS::BigInt *> integer(cx, value.toBigInt());
    JSString *digits = JS::BigIntToString(cx, integer, 10);
    if (!digits || !stringToHost(cx, digits, result)) {
      return false;
    }
    result->kind = MFJS_BIGINT;
  } else if (value.isObject()) {
    JS::RootedObject object(cx, &value.toObject());
    bool isArray = false;
    if (depth < MAX_ARRAY_DEPTH && !JS::IsArrayObject(cx, object, &isArray)) {
      return false;
    }
    mfjs_kind typed = JS_IsTypedArrayObject(object) ? kindOfTypedArray(object) : MFJS_OBJECT;
    if (typed != MFJS_OBJECT) {
      size_t size = JS_GetArrayBufferViewByteLength(object);
      char *copy = engine->arena.allocate<char>(size);
      JS::AutoCheckCannotGC nogc(cx);
      bool isShared;
      memcpy(copy, JS_GetArrayBufferViewData(object, &isShared, nogc), size);
      result->kind = typed;
      result->length = static_cast<int32_t>(JS_GetTypedArrayLength(object));
      result->as.data = copy;
      return true;
    }
    if (!isArray) {
      result->kind = JS::IsCallable(object) ? MFJS_FUNCTION : MFJS_OBJECT;
      result->as.object = hold(engine, object);
      return true;
    }
    uint32_t length;
    if (!JS::GetArrayLength(cx, object, &length)) {
      return false;
    }
    auto *items = engine->arena.allocate<mfjs_value>(length);
    JS::RootedValue item(cx);
    for (uint32_t i = 0; i < length; i++) {
      if (!JS_GetElement(cx, object, i, &item) || !toHost(cx, item, &items[i], depth + 1)) {
        dropHandles(engine, items, static_cast<int32_t>(i));
        return false;
      }
    }
    result->kind = MFJS_ARRAY;
    result->length = static_cast<int32_t>(length);
    result->as.items = items;
  } else {
    JS_ReportErrorUTF8(cx, "mfjs: a Symbol cannot be passed to the host");
    return false;
  }
  return true;
}

// ---- Calls into the host ----

bool callHost(JSContext *cx, unsigned argc, JS::Value *vp) {
  JS::CallArgs args = JS::CallArgsFromVp(argc, vp);
  mfjs_engine *engine = engineOf(cx);
  JSObject *holder = &js::GetFunctionNativeReserved(&args.callee(), 0).toObject();
  int64_t id = static_cast<HostFunction *>(JS::GetReservedSlot(holder, 0).toPrivate())->id;
  if (!engine->host.call) {
    JS_ReportErrorUTF8(cx, "mfjs: the host has no `call` function");
    return false;
  }

  Arena::Mark start = engine->arena.mark();
  Arena::Mark base = engine->base;
  auto *argv = engine->arena.allocate<mfjs_value>(args.length());
  for (unsigned i = 0; i < args.length(); i++) {
    if (!toHost(cx, args[i], &argv[i])) {
      dropHandles(engine, argv, static_cast<int32_t>(i));
      engine->arena.rewind(start);
      return false;
    }
  }

  JS::RootedValue outerResult(cx, engine->callbackResult->get());
  engine->callbackResult->setUndefined();
  engine->base = engine->arena.mark();
  int32_t failed = engine->host.call(engine->host.context, id, static_cast<int32_t>(args.length()), argv);
  engine->base = base;
  engine->arena.rewind(start);
  JS::RootedValue result(cx, engine->callbackResult->get());
  engine->callbackResult->set(outerResult);

  if (!failed) {
    args.rval().set(result);
    return true;
  }
  if (result.isUndefined()) {
    JS_ReportErrorUTF8(cx, "a host function failed");
  } else {
    JS_SetPendingException(cx, result);
  }
  return false;
}

bool print(JSContext *cx, bool isError, JS::HandleString string) {
  mfjs_engine *engine = engineOf(cx);
  JS::UniqueChars text = JS_EncodeStringToUTF8(cx, string);
  if (!text) {
    return false;
  }
  if (engine->host.print) {
    engine->host.print(engine->host.context, isError, text.get(), strlen(text.get()));
  } else {
    fprintf(isError ? stderr : stdout, "%s\n", text.get());
  }
  return true;
}

bool print(JSContext *cx, unsigned argc, JS::Value *vp) {
  JS::CallArgs args = JS::CallArgsFromVp(argc, vp);
  JS::RootedString string(cx, args[1].toString());
  if (!print(cx, args[0].toBoolean(), string)) {
    return false;
  }
  args.rval().setUndefined();
  return true;
}

// ---- Errors ----

// `object[name]` as UTF-8, or `fallback` if it is no string.
std::string textProperty(JSContext *cx, JS::HandleObject object, const char *name, const char *fallback) {
  JS::RootedValue value(cx);
  if (!JS_GetProperty(cx, object, name, &value)) {
    JS_ClearPendingException(cx);
    return fallback;
  }
  if (!value.isString()) {
    return fallback;
  }
  JS::RootedString string(cx, value.toString());
  JS::UniqueChars text = JS_EncodeStringToUTF8(cx, string);
  if (!text) {
    JS_ClearPendingException(cx);
    return fallback;
  }
  return text.get();
}

// Move the pending exception to engine->error.
void takeError(mfjs_engine *engine) {
  JSContext *cx = engine->cx;
  engine->errorName.clear();
  engine->errorMessage = "JavaScript execution was terminated";
  engine->errorStack.clear();
  engine->error.host_error = 0;

  JS::RootedValue exception(cx);
  if (JS_GetPendingException(cx, &exception)) {
    JS_ClearPendingException(cx);
    JS::RootedObject object(cx, exception.isObject() ? &exception.toObject() : nullptr);
    if (object) {
      engine->errorName = textProperty(cx, object, "name", "");
      engine->errorMessage = textProperty(cx, object, "message", "a value that is not an Error was thrown");
      engine->errorStack = textProperty(cx, object, "stack", "");
      JS::RootedValue id(cx);
      if (JS_GetProperty(cx, object, HOST_ERROR, &id) && id.isNumber()) {
        engine->error.host_error = static_cast<int64_t>(id.toNumber());
      }
    } else {
      JS::RootedString string(cx, JS::ToString(cx, exception));
      JS::UniqueChars text = string ? JS_EncodeStringToUTF8(cx, string) : nullptr;
      engine->errorMessage = text ? text.get() : "a value that is not an Error was thrown";
    }
    JS_ClearPendingException(cx);
  }
  engine->error.name = engine->errorName.c_str();
  engine->error.message = engine->errorMessage.c_str();
  engine->error.stack = engine->errorStack.c_str();
}

// ---- Work left for the end of a call ----

// Called during a garbage collection.
void onCleanupNeeded(JSFunction *cleanup, JSObject *, void *data) {
  static_cast<mfjs_engine *>(data)->cleanups.emplace_back(JS_GetFunctionObject(cleanup));
}

// Settle promises and run the callbacks of FinalizationRegistry objects.
void runJobs(mfjs_engine *engine) {
  JSContext *cx = engine->cx;
  js::RunJobs(cx);
  while (!engine->cleanups.empty()) {
    JS::RootedValue cleanup(cx, JS::ObjectValue(*engine->cleanups.back().get()));
    engine->cleanups.pop_back();
    JS::RootedValue value(cx);
    if (!JS::Call(cx, JS::UndefinedHandleValue, cleanup, JS::HandleValueArray::empty(), &value) &&
        JS_GetPendingException(cx, &value)) {
      // No caller to tell. As after an uncaught error in a browser, the console has it
      JS_ClearPendingException(cx);
      JS::RootedString text(cx, JS::ToString(cx, value));
      if (text) {
        print(cx, true, text);
      }
      JS_ClearPendingException(cx);
    }
    js::RunJobs(cx);
  }
}

// ---- Entry points ----

// The scope of one call from the host.
class Entry {
public:
  explicit Entry(mfjs_engine *engine) : engine(engine) {
    if (engine->depth++ == 0) {
      freeReleasedHandles(engine);
    }
    engine->arena.rewind(engine->base);
  }

  ~Entry() {
    if (engine->depth == 1) {
      runJobs(engine);
    }
    if (--engine->depth > 0) {
      return;
    }
    while (!engine->collected.empty()) {
      int64_t id = engine->collected.back();
      engine->collected.pop_back();
      if (engine->host.released) {
        engine->host.released(engine->host.context, id);
      }
    }
  }

  // The status of a call that succeeded or left an exception pending.
  int32_t finish(bool ok) {
    if (!ok) {
      takeError(engine);
    }
    return ok ? MFJS_OK : MFJS_ERROR;
  }

private:
  mfjs_engine *engine;
};

bool onOwnThread(const mfjs_engine *engine) {
  return threadEngine == engine; // unlike a thread's id, never true for a later thread
}

JSObject *objectOf(mfjs_engine *engine, mfjs_object *target) {
  return target ? target->object.get() : engine->global->get();
}

bool argumentsToJs(JSContext *cx, int32_t argc, const mfjs_value *argv, JS::RootedVector<JS::Value> &result) {
  if (!result.resize(argc)) {
    return false;
  }
  for (int32_t i = 0; i < argc; i++) {
    if (!toJs(cx, argv[i], result[i])) {
      return false;
    }
  }
  return true;
}

// The size of the calling thread's stack.
size_t threadStackSize() {
#if defined(_WIN32)
  unsigned long long low, high;
  GetCurrentThreadStackLimits(&low, &high);
  return high - low;
#elif defined(__APPLE__)
  return pthread_get_stacksize_np(pthread_self());
#else
  size_t size = 1024 * 1024;
  pthread_attr_t attributes;
  if (pthread_getattr_np(pthread_self(), &attributes) == 0) {
    void *low;
    pthread_attr_getstack(&attributes, &low, &size);
    pthread_attr_destroy(&attributes);
  }
  return size;
#endif
}

bool initialize(mfjs_engine *engine) {
  static std::once_flag once;
  static bool initialized = false;
  std::call_once(once, [] {
    initialized = JS_Init();
#if !defined(_WIN32)
    atexit(shutDown);
#endif
  });
  if (!initialized) {
    return false;
  }
  JSContext *cx = engine->cx = JS_NewContext(JS::DefaultHeapMaxBytes);
  if (!cx) {
    return false;
  }
  JS_SetContextPrivate(cx, engine);
  size_t stack = threadStackSize();
  JS_SetNativeStackQuota(cx, stack > 2 * STACK_RESERVE ? stack - STACK_RESERVE : stack / 2);
  JS::ContextOptionsRef(cx).setWasm(true).setAsyncStack(true);
  if (!js::UseInternalJobQueues(cx) || !JS::InitSelfHostedCode(cx)) {
    return false;
  }
  // No limit, unless the variable JS_GC_MAX_MB sets one (patches/gc-max-bytes.patch)
  JS_SetGCParameter(cx, JSGC_MAX_BYTES, UINT32_MAX);
  // A host has no frame deadline that justifies smaller, more frequent nursery collections
  JS_SetGCParameter(cx, JSGC_NURSERY_MAX_TIME_GOAL_MS, 0);
  if (!JS_AddExtraGCRootsTracer(cx, traceRoots, engine)) {
    return false;
  }
  JS::SetHostCleanupFinalizationRegistryCallback(cx, onCleanupNeeded, engine);

  static const JSClass GLOBAL_CLASS = {"global", JSCLASS_GLOBAL_FLAGS, &JS::DefaultGlobalClassOps};
  JS::RealmOptions options;
  options.creationOptions().setSharedMemoryAndAtomicsEnabled(true);
  engine->callbackResult = std::make_unique<JS::PersistentRootedValue>(cx);
  engine->global = std::make_unique<JS::PersistentRootedObject>(
    cx, JS_NewGlobalObject(cx, &GLOBAL_CLASS, nullptr, JS::FireOnNewGlobalHook, options));
  if (!*engine->global) {
    return false;
  }
  JS::EnterRealm(cx, *engine->global);

  mfjs_value setup;
  if (mfjs_eval(engine, PRELUDE, strlen(PRELUDE), "mfjs", &setup) != MFJS_OK) {
    return false;
  }
  JS::RootedValue function(cx, JS::ObjectValue(*setup.as.object->object.get()));
  mfjs_release(engine, setup.as.object);
  JSFunction *printer = JS_NewFunction(cx, print, 2, 0, "print");
  if (!printer) {
    return false;
  }
  JS::RootedValue argument(cx, JS::ObjectValue(*JS_GetFunctionObject(printer)));
  JS::RootedValue ignored(cx);
  return JS::Call(cx, JS::UndefinedHandleValue, function, JS::HandleValueArray(argument), &ignored);
}

}  // namespace

int32_t mfjs_abi(void) {
  return MFJS_ABI;
}

mfjs_engine *mfjs_create(const mfjs_host *host) {
  if (threadEngine) {
    return nullptr;
  }
  auto *engine = threadEngine = new mfjs_engine;
  if (host) {
    engine->host = *host;
  }
  if (!initialize(engine)) {
    mfjs_destroy(engine);
    return nullptr;
  }
  return engine;
}

int32_t mfjs_destroy(mfjs_engine *engine) {
  if (!onOwnThread(engine)) {
    return MFJS_WRONG_THREAD;
  }
  if (engine->cx) {
    while (engine->handles) {
      freeHandle(engine, engine->handles);
    }
    engine->global.reset();
    engine->callbackResult.reset();
    JS::LeaveRealm(engine->cx, nullptr);
    JS_DestroyContext(engine->cx);
  }
  if (engine->host.released) {
    for (int64_t id : engine->collected) {
      engine->host.released(engine->host.context, id);
    }
  }
  delete engine;
  threadEngine = nullptr;
  return MFJS_OK;
}

const mfjs_error_info *mfjs_last_error(mfjs_engine *engine) {
  return &engine->error;
}

int32_t mfjs_eval(mfjs_engine *engine, const char *source, size_t length, const char *filename, mfjs_value *result) {
  if (!onOwnThread(engine)) {
    return MFJS_WRONG_THREAD;
  }
  Entry entry(engine);
  JSContext *cx = engine->cx;
  JS::CompileOptions options(cx);
  options.setFileAndLine(filename ? filename : "eval", 1);
  JS::SourceText<mozilla::Utf8Unit> text;
  JS::RootedValue value(cx);
  return entry.finish(text.init(cx, source, length, JS::SourceOwnership::Borrowed) &&
                      JS::Evaluate(cx, options, text, &value) && toHost(cx, value, result));
}

int32_t mfjs_key(mfjs_engine *engine, const char *name) {
  if (!onOwnThread(engine)) {
    return -MFJS_WRONG_THREAD;
  }
  auto known = engine->keyOfName.find(name);
  if (known != engine->keyOfName.end()) {
    return known->second;
  }
  JSContext *cx = engine->cx;
  JS::RootedString string(cx, JS_NewStringCopyUTF8N(cx, JS::UTF8Chars(name, strlen(name))));
  JS::RootedId key(cx);
  if (!string || !JS_StringToId(cx, string, &key)) {
    takeError(engine);
    return -MFJS_ERROR;
  }
  auto index = static_cast<int32_t>(engine->keys.size());
  engine->keys.emplace_back(key);
  engine->keyOfName.emplace(name, index);
  return index;
}

int32_t mfjs_get(mfjs_engine *engine, mfjs_object *target, int32_t key, mfjs_value *result) {
  if (!onOwnThread(engine)) {
    return MFJS_WRONG_THREAD;
  }
  Entry entry(engine);
  JSContext *cx = engine->cx;
  JS::RootedObject object(cx, objectOf(engine, target));
  JS::RootedValue value(cx, JS::ObjectValue(*object));
  if (key != MFJS_SELF) {
    JS::RootedId id(cx, engine->keys[key]);
    if (!JS_GetPropertyById(cx, object, id, &value)) {
      return entry.finish(false);
    }
  }
  return entry.finish(toHost(cx, value, result));
}

int32_t mfjs_set(mfjs_engine *engine, mfjs_object *target, int32_t key, const mfjs_value *value) {
  if (!onOwnThread(engine)) {
    return MFJS_WRONG_THREAD;
  }
  Entry entry(engine);
  JSContext *cx = engine->cx;
  JS::RootedObject object(cx, objectOf(engine, target));
  JS::RootedId id(cx, engine->keys[key]);
  JS::RootedValue converted(cx);
  return entry.finish(toJs(cx, *value, &converted) && JS_SetPropertyById(cx, object, id, converted));
}

int32_t mfjs_call(mfjs_engine *engine, mfjs_object *target, int32_t key, int32_t argc, const mfjs_value *argv,
                  mfjs_value *result) {
  if (!onOwnThread(engine)) {
    return MFJS_WRONG_THREAD;
  }
  Entry entry(engine);
  JSContext *cx = engine->cx;
  JS::RootedObject object(cx, objectOf(engine, target));
  JS::RootedValue self(cx);
  JS::RootedValue function(cx, JS::ObjectValue(*object));
  if (key != MFJS_SELF) {
    JS::RootedId id(cx, engine->keys[key]);
    if (!JS_GetPropertyById(cx, object, id, &function)) {
      return entry.finish(false);
    }
    self.setObject(*object);
  }
  JS::RootedVector<JS::Value> arguments(cx);
  JS::RootedValue value(cx);
  return entry.finish(argumentsToJs(cx, argc, argv, arguments) &&
                      JS::Call(cx, self, function, arguments, &value) && toHost(cx, value, result));
}

int32_t mfjs_apply(mfjs_engine *engine, mfjs_object *function, mfjs_object *self, int32_t argc,
                   const mfjs_value *argv, mfjs_value *result) {
  if (!onOwnThread(engine)) {
    return MFJS_WRONG_THREAD;
  }
  Entry entry(engine);
  JSContext *cx = engine->cx;
  JS::RootedValue callee(cx, JS::ObjectValue(*function->object.get()));
  JS::RootedValue receiver(cx);
  if (self) {
    receiver.setObject(*self->object.get());
  }
  JS::RootedVector<JS::Value> arguments(cx);
  JS::RootedValue value(cx);
  return entry.finish(argumentsToJs(cx, argc, argv, arguments) &&
                      JS::Call(cx, receiver, callee, arguments, &value) && toHost(cx, value, result));
}

int32_t mfjs_construct(mfjs_engine *engine, mfjs_object *target, int32_t key, int32_t argc, const mfjs_value *argv,
                       mfjs_value *result) {
  if (!onOwnThread(engine)) {
    return MFJS_WRONG_THREAD;
  }
  Entry entry(engine);
  JSContext *cx = engine->cx;
  JS::RootedObject object(cx, objectOf(engine, target));
  JS::RootedValue function(cx, JS::ObjectValue(*object));
  if (key != MFJS_SELF) {
    JS::RootedId id(cx, engine->keys[key]);
    if (!JS_GetPropertyById(cx, object, id, &function)) {
      return entry.finish(false);
    }
  }
  JS::RootedVector<JS::Value> arguments(cx);
  JS::RootedObject created(cx);
  if (!argumentsToJs(cx, argc, argv, arguments) || !JS::Construct(cx, function, arguments, &created)) {
    return entry.finish(false);
  }
  JS::RootedValue value(cx, JS::ObjectValue(*created));
  return entry.finish(toHost(cx, value, result));
}

void mfjs_release(mfjs_engine *engine, mfjs_object *object) {
  if (onOwnThread(engine)) {
    freeHandle(engine, object);
    return;
  }
  std::lock_guard<std::mutex> lock(engine->mutex);
  engine->released.push_back(object);
}

int32_t mfjs_return(mfjs_engine *engine, const mfjs_value *value) {
  if (!onOwnThread(engine)) {
    return MFJS_WRONG_THREAD;
  }
  JS::RootedValue converted(engine->cx);
  if (!toJs(engine->cx, *value, &converted)) {
    takeError(engine);
    return MFJS_ERROR;
  }
  engine->callbackResult->set(converted);
  return MFJS_OK;
}

int32_t mfjs_throw(mfjs_engine *engine, const char *message, int64_t host_error) {
  if (!onOwnThread(engine)) {
    return MFJS_WRONG_THREAD;
  }
  JSContext *cx = engine->cx;
  JS_ReportErrorUTF8(cx, "%s", message);
  JS::RootedValue exception(cx);
  if (!JS_GetPendingException(cx, &exception)) {
    return MFJS_ERROR;
  }
  JS_ClearPendingException(cx);
  if (host_error != 0 && exception.isObject()) {
    JS::RootedObject object(cx, &exception.toObject());
    if (!JS_DefineProperty(cx, object, HOST_ERROR, static_cast<double>(host_error), 0)) {
      JS_ClearPendingException(cx);
    }
  }
  engine->callbackResult->set(exception);
  return MFJS_OK;
}

int32_t mfjs_collect(mfjs_engine *engine, int32_t shrink) {
  if (!onOwnThread(engine)) {
    return MFJS_WRONG_THREAD;
  }
  Entry entry(engine);
  JS::PrepareForFullGC(engine->cx);
  JS::NonIncrementalGC(engine->cx, shrink ? JS::GCOptions::Shrink : JS::GCOptions::Normal, JS::GCReason::API);
  return MFJS_OK;
}
