/*
 * The Python binding of mfjs.h.
 *
 * It uses only the limited API of Python 3.11, so that one build serves this and all later
 * versions of Python.
 */
#define Py_LIMITED_API 0x030B0000
#include <Python.h>

#include "mfjs.h"

#include <limits.h>
#include <string.h>

typedef struct {
  PyObject_HEAD
  mfjs_engine *js;        /* NULL once closed */
  unsigned long thread;   /* the thread that owns the engine */
  PyThreadState *waiting; /* this thread's state while JavaScript runs without the GIL */
  int depth;              /* calls in progress */
  PyObject *keys;         /* dict: property name to mfjs key */
  PyObject *raised;       /* dict: id to exception, those raised by callbacks of the calls in progress */
  long long last_id;
} Engine;

/* A JavaScript object, or function as an instance of the subtype. */
typedef struct {
  PyObject_HEAD
  Engine *engine;
  mfjs_object *handle;
  PyObject *self; /* for a function read from an object: that object, its `this` */
} Object;

/* What stands behind the id of a host function. */
typedef struct {
  PyObject *function;
  int least; /* arguments it needs */
  int most;  /* and takes */
} Callback;

static PyObject *engine_type, *object_type, *function_type;
static PyObject *null, *bigint_type, *error_type, *array_type;

/* The integers a JavaScript number holds exactly end here. */
static const long long MAX_SAFE = 1LL << 53;

/* ---- Entering and leaving Python ---- */

static void raise_wrong_thread(void) {
  PyErr_SetString(PyExc_RuntimeError, "The engine belongs to another thread.");
}

/* 0 if the engine can be used here; else -1, with an exception set. */
static int check(Engine *engine) {
  if (!engine->js) {
    PyErr_SetString(PyExc_RuntimeError, "The engine is closed.");
    return -1;
  }
  if (PyThread_get_thread_ident() != engine->thread) {
    raise_wrong_thread();
    return -1;
  }
  return 0;
}

/* JavaScript calls the host: take the GIL back if this call runs without it. */
static PyThreadState *enter_python(Engine *engine) {
  PyThreadState *waiting = engine->waiting;
  engine->waiting = NULL;
  if (waiting) {
    PyEval_RestoreThread(waiting);
  }
  return waiting;
}

static void leave_python(Engine *engine, PyThreadState *waiting) {
  if (waiting) {
    engine->waiting = PyEval_SaveThread();
  }
}

/* Around everything that may run JavaScript for long. */
static void begin(Engine *engine) {
  engine->depth++;
  engine->waiting = PyEval_SaveThread();
}

static void end(Engine *engine) {
  PyThreadState *waiting = engine->waiting;
  engine->waiting = NULL;
  PyEval_RestoreThread(waiting);
  engine->depth--;
}

/* ---- Python to JavaScript ---- */

static int to_js(Engine *engine, PyObject *value, mfjs_value *result, PyObject **keep);

/*
 * Keep an object alive as long as the list `*keep`, made when first needed. Takes the reference;
 * -1 if there is no object, because making it failed, or no memory.
 */
static int hold(PyObject **keep, PyObject *object) {
  if (!object) {
    return -1;
  }
  if (!*keep) {
    *keep = PyList_New(0);
  }
  int status = *keep ? PyList_Append(*keep, object) : -1;
  Py_DECREF(object);
  return status;
}

/* Whether `object` has the attribute, given back in `result`; -1 on another error. */
static int optional_attribute(PyObject *object, const char *name, PyObject **result) {
  *result = PyObject_GetAttrString(object, name);
  if (*result) {
    return 1;
  }
  if (!PyErr_ExceptionMatches(PyExc_AttributeError)) {
    return -1;
  }
  PyErr_Clear();
  return 0;
}

static int int_attribute(PyObject *object, const char *name, long *result) {
  PyObject *value = PyObject_GetAttrString(object, name);
  if (!value) {
    return -1;
  }
  *result = PyLong_AsLong(value);
  Py_DECREF(value);
  return *result == -1 && PyErr_Occurred() ? -1 : 0;
}

/*
 * JavaScript passes a callback more arguments than it may want: `array.map(f)` calls
 * f(item, index, array). A Python function or method gets as many as it takes; for any other
 * callable, how many that is cannot be told.
 */
static int count_parameters(Callback *callback) {
  PyObject *function, *self, *code = NULL, *defaults = NULL;
  int status = -1;
  int has_function = optional_attribute(callback->function, "__func__", &function);
  if (has_function < 0) {
    return -1;
  }
  /* A bound method; a staticmethod object has __func__ but no __self__ */
  int bound = has_function ? optional_attribute(callback->function, "__self__", &self) : 0;
  if (bound < 0) {
    Py_DECREF(function);
    return -1;
  }
  if (bound) {
    Py_DECREF(self);
  }
  if (!has_function) {
    function = Py_NewRef(callback->function);
  }
  int found = optional_attribute(function, "__code__", &code);
  if (found <= 0) {
    status = found;
    goto done;
  }
  long count, flags;
  if (int_attribute(code, "co_argcount", &count) || int_attribute(code, "co_flags", &flags) ||
      optional_attribute(function, "__defaults__", &defaults) < 0) {
    goto done;
  }
  count -= bound;
  Py_ssize_t optional = defaults && PyTuple_Check(defaults) ? PyTuple_Size(defaults) : 0;
  callback->least = count > optional ? (int)(count - optional) : 0;
  if (!(flags & 0x04)) { /* CO_VARARGS */
    callback->most = count > 0 ? (int)count : 0;
  }
  status = 0;
done:
  Py_DECREF(function);
  Py_XDECREF(code);
  Py_XDECREF(defaults);
  return status;
}

static int callable_to_js(PyObject *value, mfjs_value *result) {
  Callback *callback = PyMem_Malloc(sizeof(Callback));
  if (!callback) {
    PyErr_NoMemory();
    return -1;
  }
  callback->function = value;
  callback->least = 0;
  callback->most = INT_MAX;
  if (count_parameters(callback)) {
    PyMem_Free(callback);
    return -1;
  }
  Py_INCREF(value); /* until JavaScript lets go of it: see on_released */
  result->kind = MFJS_CALLBACK;
  result->as.callback = (int64_t)(intptr_t)callback;
  return 0;
}

static int str_to_js(PyObject *value, mfjs_value *result, PyObject **keep) {
  Py_ssize_t length;
  const char *text = PyUnicode_AsUTF8AndSize(value, &length);
  if (text) {
    result->kind = length == PyUnicode_GetLength(value) ? MFJS_LATIN1 : MFJS_UTF8; /* ASCII is both */
  } else if (PyErr_ExceptionMatches(PyExc_UnicodeEncodeError)) {
    /* Half of a surrogate pair, which a JavaScript string can hold, too */
    PyErr_Clear();
    PyObject *units = PyUnicode_AsEncodedString(value, "utf-16-le", "surrogatepass");
    if (hold(keep, units)) {
      return -1;
    }
    text = PyBytes_AsString(units);
    length = PyBytes_Size(units) / 2;
    result->kind = MFJS_UTF16;
  } else {
    return -1;
  }
  if (length > INT32_MAX) {
    PyErr_SetString(PyExc_OverflowError, "The string is too long for JavaScript.");
    return -1;
  }
  result->length = (int32_t)length;
  result->as.data = text;
  return 0;
}

static int int_to_js(PyObject *value, mfjs_value *result, PyObject **keep) {
  int overflow = 0;
  long long number = 0;
  if (Py_TYPE(value) != (PyTypeObject *)bigint_type) {
    number = PyLong_AsLongLongAndOverflow(value, &overflow);
    if (number == -1 && PyErr_Occurred()) {
      return -1;
    }
    if (!overflow && number >= -MAX_SAFE && number <= MAX_SAFE) {
      result->kind = MFJS_NUMBER;
      result->as.number = (double)number;
      return 0;
    }
  }
  PyObject *digits = PyNumber_ToBase(value, 10);
  if (hold(keep, digits) || str_to_js(digits, result, keep)) {
    return -1;
  }
  result->kind = MFJS_BIGINT;
  return 0;
}

/* Room for `count` values, freed with `*keep`. */
static mfjs_value *allocate(Py_ssize_t count, PyObject **keep) {
  if (count > INT32_MAX) {
    PyErr_SetString(PyExc_OverflowError, "Too many items for JavaScript.");
    return NULL;
  }
  PyObject *memory = PyBytes_FromStringAndSize(NULL, count * (Py_ssize_t)sizeof(mfjs_value));
  return hold(keep, memory) ? NULL : (mfjs_value *)PyBytes_AsString(memory);
}

/* A list or tuple as an array. Copied first: another thread may change a list meanwhile. */
static int items_to_js(Engine *engine, PyObject *value, mfjs_value *result, PyObject **keep) {
  PyObject *copy = PySequence_Tuple(value);
  if (hold(keep, copy)) {
    return -1;
  }
  Py_ssize_t count = PyTuple_Size(copy);
  mfjs_value *items = allocate(count, keep);
  if (!items) {
    return -1;
  }
  result->kind = MFJS_ARRAY;
  result->length = 0;
  result->as.items = items;
  for (Py_ssize_t i = 0; i < count; i++) {
    int failed = to_js(engine, PyTuple_GetItem(copy, i), &items[i], keep);
    result->length++; /* also a failed item: drop_callbacks needs to see what it holds */
    if (failed) {
      return -1;
    }
  }
  return 0;
}

static int dict_to_js(Engine *engine, PyObject *value, mfjs_value *result, PyObject **keep) {
  PyObject *pairs = PyDict_Items(value);
  if (hold(keep, pairs)) {
    return -1;
  }
  Py_ssize_t count = PyList_Size(pairs);
  mfjs_value *items = allocate(count * 2, keep);
  if (!items) {
    return -1;
  }
  result->kind = MFJS_RECORD;
  result->length = 0;
  result->as.items = items;
  for (Py_ssize_t i = 0; i < count * 2; i++) {
    PyObject *item = PyTuple_GetItem(PyList_GetItem(pairs, i / 2), i % 2);
    if (i % 2 == 0 && !PyUnicode_Check(item)) {
      PyErr_SetString(PyExc_TypeError, "The keys of a dict passed to JavaScript have to be strings.");
      return -1;
    }
    int failed = to_js(engine, item, &items[i], keep);
    result->length++;
    if (failed) {
      return -1;
    }
  }
  return 0;
}

/*
 * Describe `value` in `result`. What that needs to stay alive until JavaScript has its copy goes
 * to the list `*keep`. On failure, `result` is complete enough for drop_callbacks.
 */
static int to_js(Engine *engine, PyObject *value, mfjs_value *result, PyObject **keep) {
  result->kind = MFJS_UNDEFINED;
  result->length = 0;
  result->as.callback = 0;
  if (value == Py_None) {
    return 0;
  }
  if (value == null) {
    result->kind = MFJS_NULL;
    return 0;
  }
  if (PyUnicode_Check(value)) {
    return str_to_js(value, result, keep);
  }
  if (PyBool_Check(value)) {
    result->kind = MFJS_BOOLEAN;
    result->as.boolean = value == Py_True;
    return 0;
  }
  if (PyLong_Check(value)) {
    return int_to_js(value, result, keep);
  }
  if (PyFloat_Check(value)) {
    result->kind = MFJS_NUMBER;
    result->as.number = PyFloat_AsDouble(value);
    return 0;
  }
  if (PyObject_TypeCheck(value, (PyTypeObject *)object_type)) {
    if (((Object *)value)->engine != engine) {
      PyErr_SetString(PyExc_ValueError, "The object belongs to another engine.");
      return -1;
    }
    result->kind = MFJS_OBJECT;
    result->as.object = ((Object *)value)->handle;
    return 0;
  }
  if (PyList_Check(value) || PyTuple_Check(value) || PyDict_Check(value)) {
    if (Py_EnterRecursiveCall(" while passing a value to JavaScript")) {
      return -1;
    }
    int status = PyDict_Check(value) ? dict_to_js(engine, value, result, keep)
                                     : items_to_js(engine, value, result, keep);
    Py_LeaveRecursiveCall();
    return status;
  }
  if (PyCallable_Check(value)) {
    return callable_to_js(value, result);
  }
  if (PyNumber_Check(value)) { /* such as NumPy's */
    PyObject *number = PyIndex_Check(value) ? PyNumber_Index(value) : PyNumber_Float(value);
    return hold(keep, number) ? -1 : to_js(engine, number, result, keep);
  }
  PyObject *type = PyType_GetName(Py_TYPE(value));
  if (type) {
    PyErr_Format(PyExc_TypeError, "Cannot pass a value of type %U to JavaScript.", type);
    Py_DECREF(type);
  }
  return -1;
}

static void free_callback(Callback *callback) {
  Py_DECREF(callback->function);
  PyMem_Free(callback);
}

/* Free the callbacks in values that JavaScript never got to see. */
static void drop_callbacks(const mfjs_value *values, Py_ssize_t count) {
  for (Py_ssize_t i = 0; i < count; i++) {
    if (values[i].kind == MFJS_CALLBACK) {
      free_callback((Callback *)(intptr_t)values[i].as.callback);
    } else if (values[i].kind == MFJS_ARRAY || values[i].kind == MFJS_RECORD) {
      drop_callbacks(values[i].as.items, values[i].length);
    }
  }
}

/* The arguments of a call. */
typedef struct {
  PyObject *keep; /* what `values` point to; may be NULL */
  mfjs_value *values;
  int32_t count;
  mfjs_value few[6]; /* the values, if they fit */
} Arguments;

/* For arguments the engine did not take. */
static void release_arguments(Arguments *arguments) {
  drop_callbacks(arguments->values, arguments->count);
  Py_XDECREF(arguments->keep);
}

/* From position `first` of a tuple on. Converting runs Python code, such as __index__ or a list's
 * __iter__, which may even close the engine: checked again at the end. */
static int prepare(Engine *engine, PyObject *args, Py_ssize_t first, Arguments *result) {
  Py_ssize_t count = PyTuple_Size(args) - first;
  int room = sizeof result->few / sizeof *result->few;
  result->count = 0;
  result->keep = NULL;
  result->values = count <= room ? result->few : allocate(count, &result->keep);
  if (!result->values) {
    Py_XDECREF(result->keep);
    return -1;
  }
  for (Py_ssize_t i = 0; i < count; i++) {
    int failed = to_js(engine, PyTuple_GetItem(args, first + i), &result->values[i], &result->keep);
    result->count++;
    if (failed) {
      release_arguments(result);
      return -1;
    }
  }
  if (check(engine)) {
    release_arguments(result);
    return -1;
  }
  return 0;
}

/* ---- JavaScript to Python ---- */

static PyObject *new_object(Engine *engine, const mfjs_value *value) {
  PyTypeObject *type = (PyTypeObject *)(value->kind == MFJS_FUNCTION ? function_type : object_type);
  Object *object = PyObject_New(Object, type);
  if (!object) {
    mfjs_release(engine->js, value->as.object);
    return NULL;
  }
  object->engine = (Engine *)Py_NewRef((PyObject *)engine);
  object->handle = value->as.object;
  object->self = NULL;
  return (PyObject *)object;
}

/* Give back the handles in values that are not converted. */
static void drop_handles(Engine *engine, const mfjs_value *values, int32_t count) {
  for (int32_t i = 0; i < count; i++) {
    if (values[i].kind == MFJS_OBJECT || values[i].kind == MFJS_FUNCTION) {
      mfjs_release(engine->js, values[i].as.object);
    } else if (values[i].kind == MFJS_ARRAY) {
      drop_handles(engine, values[i].as.items, values[i].length);
    }
  }
}

static PyObject *typed_array(const mfjs_value *value) {
  static const char codes[] = "bBhHiIqQfd"; /* of the array module, from MFJS_INT8S on */
  static const int sizes[] = {1, 1, 2, 2, 4, 4, 8, 8, 4, 8};
  int type = value->kind - MFJS_INT8S;
  /* "N" gives the reference away. No "#" formats: those of 3.13 do not run on earlier versions */
  return PyObject_CallFunction(array_type, "CN", codes[type],
                               PyBytes_FromStringAndSize(value->as.data, (Py_ssize_t)value->length * sizes[type]));
}

static PyObject *convert(Engine *engine, const mfjs_value *value) {
  switch (value->kind) {
    case MFJS_UNDEFINED:
      return Py_NewRef(Py_None);
    case MFJS_NULL:
      return Py_NewRef(null);
    case MFJS_BOOLEAN:
      return PyBool_FromLong(value->as.boolean);
    case MFJS_NUMBER:
      return PyFloat_FromDouble(value->as.number);
    case MFJS_LATIN1:
      return PyUnicode_DecodeLatin1(value->as.data, value->length, NULL);
    case MFJS_UTF16: {
      int little_endian = -1;
      return PyUnicode_DecodeUTF16(value->as.data, (Py_ssize_t)value->length * 2, "surrogatepass", &little_endian);
    }
    case MFJS_BIGINT:
      return PyObject_CallFunction(bigint_type, "N", PyUnicode_DecodeLatin1(value->as.data, value->length, NULL));
    case MFJS_OBJECT:
    case MFJS_FUNCTION:
      return new_object(engine, value);
    case MFJS_ARRAY: {
      PyObject *list = PyList_New(value->length);
      for (int32_t i = 0; i < value->length; i++) {
        PyObject *item = list ? convert(engine, &value->as.items[i]) : NULL;
        if (!item) {
          /* convert has dropped what is in item i, but not if there was no list to put it in */
          int32_t next = list ? i + 1 : i;
          drop_handles(engine, value->as.items + next, value->length - next);
          Py_XDECREF(list);
          return NULL;
        }
        PyList_SetItem(list, i, item);
      }
      return list;
    }
    default:
      return typed_array(value);
  }
}

/*
 * The values lie in memory that the next call into the engine reuses, and a garbage collection
 * of Python may run finalizers that make such a call: keep it out until all is converted.
 */
static PyObject *to_python(Engine *engine, const mfjs_value *value) {
  if (value->kind != MFJS_ARRAY) {
    return convert(engine, value);
  }
  int enabled = PyGC_Disable();
  PyObject *result = convert(engine, value);
  if (enabled) {
    PyGC_Enable();
  }
  return result;
}

/* ---- Errors ---- */

static int set_text(PyObject *object, const char *name, const char *text) {
  PyObject *value = PyUnicode_DecodeUTF8(text, (Py_ssize_t)strlen(text), "replace");
  int status = value ? PyObject_SetAttrString(object, name, value) : -1;
  Py_XDECREF(value);
  return status;
}

/* Raise what the last failed call threw: a callback's own exception, or an mfjs.Error. */
static void raise_error(Engine *engine) {
  const mfjs_error_info *info = mfjs_last_error(engine->js);
  if (info->host_error) {
    PyObject *id = PyLong_FromLongLong(info->host_error);
    PyObject *exception = id ? PyDict_GetItemWithError(engine->raised, id) : NULL;
    Py_XDECREF(id);
    if (exception) {
      Py_INCREF(exception);
      /* Raising sets the context to the exception being handled here: keep the callback's own */
      PyObject *context = PyException_GetContext(exception);
      PyErr_SetObject((PyObject *)Py_TYPE(exception), exception);
      if (context) {
        PyException_SetContext(exception, context);
      }
      Py_DECREF(exception);
    }
    if (PyErr_Occurred()) {
      return;
    }
    /* Not of this call: JavaScript kept the error and threw it again later */
  }
  PyObject *error = PyObject_CallFunction(error_type, "N",
    PyUnicode_FromFormat(*info->name ? "%s: %s" : "%s%s", info->name, info->message));
  if (!error) {
    return;
  }
  if (!set_text(error, "name", info->name) && !set_text(error, "message", info->message) &&
      !set_text(error, "stack", info->stack)) {
    PyErr_SetObject(error_type, error);
  }
  Py_DECREF(error);
}

/* The Python value of a finished call, or its exception. */
/* Once no call is in progress, the exceptions of callbacks are of no use any more. */
static void forget_raised(Engine *engine) {
  if (engine->depth == 0 && PyDict_Size(engine->raised) > 0) {
    /* May run finalizers, which must not see the exception */
    PyObject *type, *exception, *traceback;
    PyErr_Fetch(&type, &exception, &traceback);
    PyDict_Clear(engine->raised);
    PyErr_Restore(type, exception, traceback);
  }
}

static PyObject *finish(Engine *engine, int32_t status, const mfjs_value *result) {
  PyObject *value = NULL;
  if (status == MFJS_OK) {
    value = to_python(engine, result);
  } else if (status == MFJS_WRONG_THREAD) {
    raise_wrong_thread(); /* `check` passes on a later thread that got the ended owner's id */
  } else {
    raise_error(engine);
  }
  forget_raised(engine);
  return value;
}

/* ---- Calls from JavaScript ---- */

/* Call the function; its result goes to mfjs_return. */
static int run_callback(Engine *engine, Callback *callback, int32_t argc, const mfjs_value *argv) {
  int32_t given = argc < callback->most ? argc : callback->most;
  int32_t passed = given < callback->least ? callback->least : given;
  drop_handles(engine, argv + given, argc - given);
  PyObject *args = PyTuple_New(passed);
  if (!args) {
    drop_handles(engine, argv, given);
    return -1;
  }
  for (int32_t i = 0; i < passed; i++) {
    /* An argument JavaScript leaves out is undefined */
    PyObject *arg = i < given ? to_python(engine, &argv[i]) : Py_NewRef(Py_None);
    if (!arg) {
      if (i + 1 < given) {
        drop_handles(engine, argv + i + 1, given - i - 1);
      }
      Py_DECREF(args);
      return -1;
    }
    PyTuple_SetItem(args, i, arg);
  }
  PyObject *result = PyObject_CallObject(callback->function, args);
  Py_DECREF(args);
  if (!result) {
    return -1;
  }
  int status = -1;
  PyObject *keep = NULL;
  mfjs_value value;
  if (to_js(engine, result, &value, &keep)) {
    drop_callbacks(&value, 1);
  } else if (mfjs_return(engine->js, &value) == MFJS_OK) {
    status = 0;
  } else {
    raise_error(engine);
  }
  Py_XDECREF(keep);
  Py_DECREF(result);
  return status;
}

/* Turn the exception set into a JavaScript error that leads back to it. */
static void throw_exception(Engine *engine) {
  PyObject *type, *exception, *traceback;
  PyErr_Fetch(&type, &exception, &traceback);
  PyErr_NormalizeException(&type, &exception, &traceback);
  if (traceback) {
    PyException_SetTraceback(exception, traceback);
  }
  long long id = ++engine->last_id;
  PyObject *key = PyLong_FromLongLong(id);
  if (!key || PyDict_SetItem(engine->raised, key, exception)) {
    PyErr_Clear();
    id = 0;
  }
  PyObject *name = PyType_GetName((PyTypeObject *)type);
  PyObject *text = PyObject_Str(exception);
  if (!text) {
    PyErr_Clear();
  }
  PyObject *message = name ? PyUnicode_FromFormat(text ? "%U: %U" : "%U", name, text) : NULL;
  PyObject *utf8 = message ? PyUnicode_AsEncodedString(message, "utf-8", "replace") : NULL;
  mfjs_throw(engine->js, utf8 ? PyBytes_AsString(utf8) : "a Python function failed", id);
  PyErr_Clear();
  Py_XDECREF(key);
  Py_XDECREF(name);
  Py_XDECREF(text);
  Py_XDECREF(message);
  Py_XDECREF(utf8);
  Py_XDECREF(type);
  Py_XDECREF(exception);
  Py_XDECREF(traceback);
}

static int32_t on_call(void *context, int64_t id, int32_t argc, const mfjs_value *argv) {
  Engine *engine = context;
  PyThreadState *waiting = enter_python(engine);
  int failed = run_callback(engine, (Callback *)(intptr_t)id, argc, argv);
  if (failed) {
    throw_exception(engine);
  }
  leave_python(engine, waiting);
  return failed ? 1 : 0;
}

static void on_released(void *context, int64_t id) {
  Engine *engine = context;
  PyThreadState *waiting = enter_python(engine);
  free_callback((Callback *)(intptr_t)id);
  leave_python(engine, waiting);
}

/* console.log and its relatives, to where print() writes */
static void on_print(void *context, int32_t is_error, const char *text, size_t length) {
  Engine *engine = context;
  PyThreadState *waiting = enter_python(engine);
  PyObject *file = PySys_GetObject(is_error ? "stderr" : "stdout");
  if (file && file != Py_None) {
    Py_INCREF(file);
    PyObject *line = PyUnicode_DecodeUTF8(text, (Py_ssize_t)length, "replace");
    if (!line || PyFile_WriteObject(line, file, Py_PRINT_RAW) || PyFile_WriteString("\n", file)) {
      PyErr_WriteUnraisable(file);
    }
    Py_XDECREF(line);
    Py_DECREF(file);
  }
  leave_python(engine, waiting);
}

/* ---- mfjs.Object and mfjs.Function ---- */

static void object_dealloc(PyObject *self) {
  Object *object = (Object *)self;
  PyTypeObject *type = Py_TYPE(self);
  if (object->engine->js) {
    mfjs_release(object->engine->js, object->handle); /* from any thread */
  }
  Py_XDECREF(object->self);
  Py_DECREF(object->engine);
  PyObject_Free(self);
  Py_DECREF(type);
}

/* The mfjs key of a property name, or -1 with an exception set. */
static int32_t key_of(Engine *engine, PyObject *name) {
  PyObject *known = PyDict_GetItemWithError(engine->keys, name);
  if (known) {
    return (int32_t)PyLong_AsLong(known);
  }
  if (PyErr_Occurred()) {
    return -1;
  }
  Py_ssize_t length;
  const char *text = PyUnicode_AsUTF8AndSize(name, &length);
  if (!text) {
    return -1;
  }
  if (strlen(text) != (size_t)length) {
    PyErr_SetString(PyExc_ValueError, "A property name cannot contain a null character.");
    return -1;
  }
  int32_t key = mfjs_key(engine->js, text);
  if (key == -MFJS_WRONG_THREAD) {
    raise_wrong_thread();
    return -1;
  }
  if (key < 0) {
    raise_error(engine);
    return -1;
  }
  PyObject *value = PyLong_FromLong(key);
  int failed = !value || PyDict_SetItem(engine->keys, name, value);
  Py_XDECREF(value);
  return failed ? -1 : key;
}

static PyObject *get_property(Object *object, PyObject *name) {
  Engine *engine = object->engine;
  if (check(engine)) {
    return NULL;
  }
  int32_t key = key_of(engine, name);
  if (key < 0 || check(engine)) { /* the name's __hash__ can be Python code */
    return NULL;
  }
  mfjs_value result;
  engine->depth++;
  int32_t status = mfjs_get(engine->js, object->handle, key, &result);
  engine->depth--;
  PyObject *value = finish(engine, status, &result);
  if (value && Py_TYPE(value) == (PyTypeObject *)function_type) {
    ((Object *)value)->self = Py_NewRef((PyObject *)object);
  }
  return value;
}

static int set_property(Object *object, PyObject *name, PyObject *value) {
  Engine *engine = object->engine;
  if (!value) {
    PyErr_SetString(PyExc_TypeError, "Properties cannot be deleted from Python.");
    return -1;
  }
  if (check(engine)) {
    return -1;
  }
  int32_t key = key_of(engine, name);
  if (key < 0) {
    return -1;
  }
  PyObject *keep = NULL;
  mfjs_value converted;
  /* Converting can run Python code, which may close the engine */
  if (to_js(engine, value, &converted, &keep) || check(engine)) {
    drop_callbacks(&converted, 1);
    Py_XDECREF(keep);
    return -1;
  }
  engine->depth++;
  int32_t status = mfjs_set(engine->js, object->handle, key, &converted);
  engine->depth--;
  if (status == MFJS_WRONG_THREAD) {
    drop_callbacks(&converted, 1); /* not taken */
  }
  Py_XDECREF(keep);
  mfjs_value nothing = {MFJS_UNDEFINED, 0, {0}};
  PyObject *result = finish(engine, status, &nothing);
  Py_XDECREF(result);
  return result ? 0 : -1;
}

/* Names such as __class__ are Python's own; as JavaScript properties, they need object[name]. */
static int is_special(PyObject *name) {
  Py_ssize_t length;
  const char *text = PyUnicode_AsUTF8AndSize(name, &length);
  if (!text) {
    PyErr_Clear();
    return 0;
  }
  return length > 4 && !strncmp(text, "__", 2) && !strcmp(text + length - 2, "__");
}

static PyObject *object_getattro(PyObject *self, PyObject *name) {
  return is_special(name) ? PyObject_GenericGetAttr(self, name) : get_property((Object *)self, name);
}

static int object_setattro(PyObject *self, PyObject *name, PyObject *value) {
  return is_special(name) ? PyObject_GenericSetAttr(self, name, value) : set_property((Object *)self, name, value);
}

/* A new reference to the name for object[key], or NULL with an exception set. */
static PyObject *name_of(PyObject *key) {
  if (PyUnicode_Check(key)) {
    return Py_NewRef(key);
  }
  if (PyLong_Check(key)) {
    return PyNumber_ToBase(key, 10);
  }
  PyErr_SetString(PyExc_TypeError, "The name of a property is a string or an integer.");
  return NULL;
}

static PyObject *object_getitem(PyObject *self, PyObject *key) {
  PyObject *name = name_of(key);
  PyObject *value = name ? get_property((Object *)self, name) : NULL;
  Py_XDECREF(name);
  return value;
}

static int object_setitem(PyObject *self, PyObject *key, PyObject *value) {
  PyObject *name = name_of(key);
  int status = name ? set_property((Object *)self, name, value) : -1;
  Py_XDECREF(name);
  return status;
}

static PyObject *function_call(PyObject *self, PyObject *args, PyObject *kwargs) {
  Object *function = (Object *)self;
  Engine *engine = function->engine;
  if (kwargs && PyDict_Size(kwargs) > 0) {
    PyErr_SetString(PyExc_TypeError, "JavaScript functions take no keyword arguments.");
    return NULL;
  }
  Arguments arguments;
  if (check(engine) || prepare(engine, args, 0, &arguments)) {
    return NULL;
  }
  mfjs_object *receiver = function->self ? ((Object *)function->self)->handle : NULL;
  mfjs_value result;
  begin(engine);
  int32_t status = mfjs_apply(engine->js, function->handle, receiver, arguments.count, arguments.values, &result);
  end(engine);
  if (status == MFJS_WRONG_THREAD) {
    drop_callbacks(arguments.values, arguments.count); /* not taken */
  }
  PyObject *value = finish(engine, status, &result);
  Py_XDECREF(arguments.keep);
  return value;
}

static PyObject *new_instance(PyObject *module, PyObject *args) {
  (void)module;
  PyObject *constructor = PyTuple_Size(args) > 0 ? PyTuple_GetItem(args, 0) : NULL;
  if (!constructor || !PyObject_TypeCheck(constructor, (PyTypeObject *)function_type)) {
    PyErr_SetString(PyExc_TypeError, "The first argument of new() is the JavaScript class.");
    return NULL;
  }
  Engine *engine = ((Object *)constructor)->engine;
  Arguments arguments;
  if (check(engine) || prepare(engine, args, 1, &arguments)) {
    return NULL;
  }
  mfjs_value result;
  begin(engine);
  int32_t status = mfjs_construct(engine->js, ((Object *)constructor)->handle, MFJS_SELF, arguments.count,
                                  arguments.values, &result);
  end(engine);
  if (status == MFJS_WRONG_THREAD) {
    drop_callbacks(arguments.values, arguments.count); /* not taken */
  }
  PyObject *value = finish(engine, status, &result);
  Py_XDECREF(arguments.keep);
  return value;
}

/* ---- mfjs.Engine ---- */

static PyObject *engine_new(PyTypeObject *type, PyObject *args, PyObject *kwargs) {
  static char *names[] = {NULL};
  if (!PyArg_ParseTupleAndKeywords(args, kwargs, ":Engine", names)) {
    return NULL;
  }
  allocfunc allocate_type = (allocfunc)PyType_GetSlot(type, Py_tp_alloc);
  Engine *engine = (Engine *)allocate_type(type, 0);
  if (!engine) {
    return NULL;
  }
  engine->thread = PyThread_get_thread_ident();
  engine->keys = PyDict_New();
  engine->raised = PyDict_New();
  if (!engine->keys || !engine->raised) {
    Py_DECREF(engine);
    return NULL;
  }
  mfjs_host host = {engine, on_call, on_released, on_print};
  engine->js = mfjs_create(&host);
  if (!engine->js) {
    PyErr_SetString(PyExc_RuntimeError, "Could not start an engine. A thread can have one at a time.");
    Py_DECREF(engine);
    return NULL;
  }
  return (PyObject *)engine;
}

/* On the engine's own thread and outside of calls. */
static void destroy(Engine *engine) {
  mfjs_engine *js = engine->js;
  engine->js = NULL; /* first: letting go of callbacks can run any Python code */
  mfjs_destroy(js);
}

static void engine_dealloc(PyObject *self) {
  Engine *engine = (Engine *)self;
  PyTypeObject *type = Py_TYPE(self);
  if (engine->js) {
    PyObject *error, *exception, *traceback;
    PyErr_Fetch(&error, &exception, &traceback);
    if (PyThread_get_thread_ident() == engine->thread) {
      destroy(engine);
    } else if (PyErr_WarnEx(PyExc_ResourceWarning,
                            "An mfjs.Engine was not closed on its own thread, so its memory is lost.", 1)) {
      PyErr_WriteUnraisable(NULL);
    }
    PyErr_Restore(error, exception, traceback);
  }
  Py_XDECREF(engine->keys);
  Py_XDECREF(engine->raised);
  freefunc free_type = (freefunc)PyType_GetSlot(type, Py_tp_free);
  free_type(self);
  Py_DECREF(type);
}

static PyObject *engine_eval(PyObject *self, PyObject *args, PyObject *kwargs) {
  static char *names[] = {"source", "filename", NULL};
  Engine *engine = (Engine *)self;
  PyObject *source;
  const char *filename = "eval";
  if (!PyArg_ParseTupleAndKeywords(args, kwargs, "U|s:eval", names, &source, &filename) || check(engine)) {
    return NULL;
  }
  Py_ssize_t length;
  const char *text = PyUnicode_AsUTF8AndSize(source, &length);
  if (!text) {
    return NULL;
  }
  mfjs_value result;
  begin(engine);
  int32_t status = mfjs_eval(engine->js, text, (size_t)length, filename, &result);
  end(engine);
  return finish(engine, status, &result);
}

static PyObject *engine_collect(PyObject *self, PyObject *args, PyObject *kwargs) {
  static char *names[] = {"shrink", NULL};
  Engine *engine = (Engine *)self;
  int shrink = 0;
  if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|p:collect", names, &shrink) || check(engine)) {
    return NULL;
  }
  begin(engine);
  mfjs_collect(engine->js, shrink);
  end(engine);
  forget_raised(engine); /* of FinalizationRegistry callbacks */
  return Py_NewRef(Py_None);
}

static PyObject *engine_close(PyObject *self, PyObject *unused) {
  (void)unused;
  Engine *engine = (Engine *)self;
  if (engine->js) {
    if (check(engine)) {
      return NULL;
    }
    if (engine->depth > 0) {
      PyErr_SetString(PyExc_RuntimeError, "The engine cannot be closed by a function it calls.");
      return NULL;
    }
    destroy(engine);
  }
  return Py_NewRef(Py_None);
}

static PyObject *engine_enter(PyObject *self, PyObject *unused) {
  (void)unused;
  return Py_NewRef(self);
}

static PyObject *engine_exit(PyObject *self, PyObject *args) {
  (void)args;
  return engine_close(self, NULL);
}

/* ---- mfjs.null ---- */

static PyObject *null_repr(PyObject *self) {
  (void)self;
  return PyUnicode_FromString("mfjs.null");
}

static int null_bool(PyObject *self) {
  (void)self;
  return 0;
}

/* ---- The module ---- */

static PyMethodDef engine_methods[] = {
  {"eval", (PyCFunction)(void (*)(void))engine_eval, METH_VARARGS | METH_KEYWORDS,
   "eval($self, source, filename='eval')\n--\n\nRun a script and return the value of its last expression."},
  {"collect", (PyCFunction)(void (*)(void))engine_collect, METH_VARARGS | METH_KEYWORDS,
   "collect($self, shrink=False)\n--\n\nCollect garbage; with shrink, also return freed memory to the system."},
  {"close", engine_close, METH_NOARGS,
   "close($self)\n--\n\nEnd the engine. Its objects cannot be used afterwards."},
  {"__enter__", engine_enter, METH_NOARGS, NULL},
  {"__exit__", engine_exit, METH_VARARGS, NULL},
  {NULL, NULL, 0, NULL},
};

static PyType_Slot engine_slots[] = {
  {Py_tp_doc, "Engine()\n--\n\nA JavaScript engine, for use on the thread that creates it."},
  {Py_tp_new, engine_new},
  {Py_tp_dealloc, engine_dealloc},
  {Py_tp_methods, engine_methods},
  {0, NULL},
};

static PyType_Slot object_slots[] = {
  {Py_tp_doc, "A JavaScript object. Its attributes and items are the object's properties."},
  {Py_tp_dealloc, object_dealloc},
  {Py_tp_getattro, object_getattro},
  {Py_tp_setattro, object_setattro},
  {Py_mp_subscript, object_getitem},
  {Py_mp_ass_subscript, object_setitem},
  {0, NULL},
};

static PyType_Slot function_slots[] = {
  {Py_tp_doc, "A JavaScript function. Read from an object, it is called as that object's method."},
  {Py_tp_dealloc, object_dealloc},
  {Py_tp_call, function_call},
  {0, NULL},
};

static PyType_Slot null_slots[] = {
  {Py_tp_doc, "The type of null."},
  {Py_tp_repr, null_repr},
  {Py_nb_bool, null_bool},
  {0, NULL},
};

static PyType_Spec engine_spec = {"mfjs.Engine", sizeof(Engine), 0, Py_TPFLAGS_DEFAULT, engine_slots};
static PyType_Spec object_spec = {
  "mfjs.Object", sizeof(Object), 0,
  Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE | Py_TPFLAGS_DISALLOW_INSTANTIATION, object_slots};
static PyType_Spec function_spec = {
  "mfjs.Function", sizeof(Object), 0, Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION, function_slots};
static PyType_Spec null_spec = {
  "mfjs.Null", sizeof(PyObject), 0, Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION, null_slots};

static PyMethodDef functions[] = {
  {"new", new_instance, METH_VARARGS, "new($module, cls, /, *args)\n--\n\nAn instance of a JavaScript class: new cls(...args)."},
  {NULL, NULL, 0, NULL},
};

static struct PyModuleDef definition = {
  PyModuleDef_HEAD_INIT, "_mfjs", NULL, -1, functions, NULL, NULL, NULL, NULL,
};

PyMODINIT_FUNC PyInit__mfjs(void) {
  if (mfjs_abi() != MFJS_ABI) {
    PyErr_SetString(PyExc_ImportError, "The mfjs library next to this module has another version.");
    return NULL;
  }
  PyObject *null_type = PyType_FromSpec(&null_spec);
  null = null_type ? (PyObject *)PyObject_New(PyObject, (PyTypeObject *)null_type) : NULL;
  engine_type = PyType_FromSpec(&engine_spec);
  object_type = PyType_FromSpec(&object_spec);
  function_type = object_type ? PyType_FromSpecWithBases(&function_spec, object_type) : NULL;
  bigint_type = PyObject_CallFunction((PyObject *)&PyType_Type, "s(O){s:s,s:s}", "BigInt", &PyLong_Type, "__module__",
                                      "mfjs", "__doc__", "A JavaScript BigInt; any other int crosses as a number.");
  error_type = PyErr_NewExceptionWithDoc("mfjs.Error",
    "An error thrown by JavaScript, with its name, message and stack.", NULL, NULL);
  PyObject *array_module = PyImport_ImportModule("array");
  array_type = array_module ? PyObject_GetAttrString(array_module, "array") : NULL;
  Py_XDECREF(array_module);
  PyObject *module = PyModule_Create(&definition);
  if (!null || !engine_type || !function_type || !bigint_type || !error_type || !array_type || !module ||
      PyModule_AddObjectRef(module, "Engine", engine_type) || PyModule_AddObjectRef(module, "Object", object_type) ||
      PyModule_AddObjectRef(module, "Function", function_type) || PyModule_AddObjectRef(module, "Null", null_type) ||
      PyModule_AddObjectRef(module, "null", null) || PyModule_AddObjectRef(module, "BigInt", bigint_type) ||
      PyModule_AddObjectRef(module, "Error", error_type)) {
    Py_XDECREF(module);
    return NULL;
  }
  return module;
}
