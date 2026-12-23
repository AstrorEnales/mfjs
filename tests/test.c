/* Checks of the mfjs contract, in plain C. */
#include "mfjs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define CHECK(condition)                                           \
  do {                                                             \
    if (!(condition)) {                                            \
      failures++;                                                  \
      printf("FAIL line %d: %s\n", __LINE__, #condition);          \
    }                                                              \
  } while (0)

static mfjs_engine *js;
static int released = 0;
static int destroying = 0;
static int unconverted = 0; /* released callbacks with ids from 10 on */
static size_t printed_length = 0;
static char printed[64];

static int is_text(const mfjs_value *value, const char *expected) {
  return value->kind == MFJS_LATIN1 && value->length == (int32_t)strlen(expected) &&
         memcmp(value->as.data, expected, value->length) == 0;
}

static mfjs_value text(const char *s) {
  mfjs_value value = {MFJS_UTF8, (int32_t)strlen(s), {0}};
  value.as.data = s;
  return value;
}

static mfjs_value number(double n) {
  mfjs_value value = {MFJS_NUMBER, 0, {0}};
  value.as.number = n;
  return value;
}

static mfjs_value eval(const char *source) {
  mfjs_value result = {-1, 0, {0}};
  if (mfjs_eval(js, source, strlen(source), "test.js", &result) != MFJS_OK) {
    result.kind = -1;
  }
  return result;
}

static int32_t call(void *context, int64_t id, int32_t argc, const mfjs_value *argv) {
  CHECK(context == &failures);
  if (id == 1) { /* add one, calling back into the engine on the way */
    CHECK(argc == 2 && is_text(&argv[1], "kept"));
    mfjs_value inner = eval("'x'.repeat(100000)");
    CHECK(inner.kind == MFJS_LATIN1 && inner.length == 100000);
    inner = eval("null.x");
    CHECK(inner.kind == -1);
    CHECK(is_text(&argv[1], "kept")); /* arguments outlive nested calls */
    CHECK(mfjs_destroy(js) == MFJS_ERROR);
    mfjs_value result = number(argv[0].as.number + 1);
    CHECK(mfjs_return(js, &result) == MFJS_OK);
    return 0;
  }
  mfjs_throw(js, "from the host \xce\xb2", 77);
  return 1;
}

static void on_released(void *context, int64_t id) {
  (void)context;
  if (id >= 10) {
    unconverted++;
    return;
  }
  CHECK(id == 1 || id == 2);
  released++;
  if (!destroying) { /* the engine can be used here, but not destroyed */
    CHECK(mfjs_destroy(js) == MFJS_ERROR);
    mfjs_value inner = eval("'x'.repeat(10)");
    CHECK(inner.kind == MFJS_LATIN1 && inner.length == 10);
  }
}

static void on_print(void *context, int32_t is_error, const char *s, size_t length) {
  (void)context;
  snprintf(printed, sizeof printed, "%d:%.*s", is_error, (int)length, s);
  printed_length = length;
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0); /* keep the output of a crashing run */
  mfjs_host host = {&failures, call, on_released, on_print};
  CHECK(mfjs_abi() == MFJS_ABI);
  js = mfjs_create(&host);
  if (!js) {
    printf("no engine\n");
    return 1;
  }
  mfjs_value result, args[2];

  /* Values out */
  CHECK(eval("undefined").kind == MFJS_UNDEFINED);
  CHECK(eval("null").kind == MFJS_NULL);
  result = eval("1 < 2");
  CHECK(result.kind == MFJS_BOOLEAN && result.as.boolean == 1);
  result = eval("2 ** 40 + 0.5");
  CHECK(result.kind == MFJS_NUMBER && result.as.number == 1099511627776.5);
  result = eval("'\\u03b2'");
  CHECK(result.kind == MFJS_UTF16 && result.length == 1 && *(const uint16_t *)result.as.data == 0x3b2);
  result = eval("[1, ['a'], {}]");
  CHECK(result.kind == MFJS_ARRAY && result.length == 3);
  CHECK(result.as.items[0].as.number == 1);
  CHECK(result.as.items[1].kind == MFJS_ARRAY && is_text(&result.as.items[1].as.items[0], "a"));
  CHECK(result.as.items[2].kind == MFJS_OBJECT);
  mfjs_release(js, result.as.items[2].as.object);
  result = eval("(class {})");
  CHECK(result.kind == MFJS_FUNCTION);
  mfjs_release(js, result.as.object);
  result = eval("(() => { const a = []; a.push(a); return a; })()");
  CHECK(result.kind == MFJS_ARRAY && result.as.items[0].kind == MFJS_OBJECT);
  mfjs_release(js, result.as.items[0].as.object);
  CHECK(eval("new Array(2 ** 32 - 1)").kind == -1);

  /* Calls, construction, properties and arrays in */
  result = eval("({f(a, b) { return this.k + a.length + b; }, k: 'k', C: class { constructor(x) { this.x = x; } }})");
  CHECK(result.kind == MFJS_OBJECT);
  mfjs_object *object = result.as.object;
  int32_t f = mfjs_key(js, "f"), k = mfjs_key(js, "k"), c = mfjs_key(js, "C"), x = mfjs_key(js, "x");
  CHECK(f >= 0 && mfjs_key(js, "f") == f && k != f);
  int32_t beta = mfjs_key(js, "\xce\xb2"), one = mfjs_key(js, "1");
  mfjs_value unusual = eval("({'\\u03b2': 'beta', 1: 'one'})");
  mfjs_collect(js, 1);
  CHECK(mfjs_get(js, unusual.as.object, beta, &result) == MFJS_OK && is_text(&result, "beta"));
  CHECK(mfjs_get(js, unusual.as.object, one, &result) == MFJS_OK && is_text(&result, "one"));
  mfjs_release(js, unusual.as.object);
  mfjs_value items[2] = {number(1), number(2)};
  args[0] = (mfjs_value){MFJS_ARRAY, 2, {0}};
  args[0].as.items = items;
  args[1] = text("!");
  CHECK(mfjs_call(js, object, f, 2, args, &result) == MFJS_OK && is_text(&result, "k2!"));
  CHECK(mfjs_construct(js, object, c, 1, &args[1], &result) == MFJS_OK && result.kind == MFJS_OBJECT);
  mfjs_object *created = result.as.object;
  CHECK(mfjs_get(js, created, x, &result) == MFJS_OK && is_text(&result, "!"));
  args[0] = number(5);
  CHECK(mfjs_set(js, created, x, args) == MFJS_OK);
  args[0] = (mfjs_value){MFJS_RECORD, 4, {0}};
  mfjs_value fields[4] = {text("\xce\xb2"), number(6), text("7"), text("seven")};
  args[0].as.items = fields;
  mfjs_object *function = eval("(function (o) { 'use strict'; return this ? this.x + o['\\u03b2'] : o[7]; })").as.object;
  CHECK(mfjs_apply(js, function, created, 1, args, &result) == MFJS_OK && result.as.number == 11);
  CHECK(mfjs_apply(js, function, NULL, 1, args, &result) == MFJS_OK && is_text(&result, "seven"));
  mfjs_release(js, function);
  mfjs_collect(js, 1); /* handles survive a compacting collection */
  CHECK(mfjs_get(js, created, x, &result) == MFJS_OK && result.as.number == 5);
  mfjs_release(js, created);
  mfjs_release(js, object);

  /* BigInts and typed arrays */
  args[0] = text("-123456789012345678901234567890");
  args[0].kind = MFJS_BIGINT;
  object = eval("(n) => n * 2n").as.object;
  CHECK(mfjs_call(js, object, MFJS_SELF, 1, args, &result) == MFJS_OK);
  CHECK(result.kind == MFJS_BIGINT && result.length == 31);
  CHECK(memcmp(result.as.data, "-246913578024691357802469135780", 31) == 0);
  mfjs_release(js, object);
  result = eval("new Int32Array([7, -8, 9]).subarray(1)");
  CHECK(result.kind == MFJS_INT32S && result.length == 2);
  CHECK(((const int32_t *)result.as.data)[0] == -8 && ((const int32_t *)result.as.data)[1] == 9);
  CHECK(eval("new Float64Array(0)").kind == MFJS_FLOAT64S);

  /* Errors */
  CHECK(mfjs_call(js, NULL, mfjs_key(js, "missing"), 0, NULL, &result) == MFJS_ERROR);
  CHECK(strcmp(mfjs_last_error(js)->name, "TypeError") == 0);
  CHECK(eval("throw 'plain'").kind == -1 && strcmp(mfjs_last_error(js)->message, "plain") == 0);
  CHECK(eval("Symbol()").kind == -1);
  uint64_t bits = 0xfffe000000001234; /* a NaN no JavaScript code makes */
  memcpy(&args[0].as.number, &bits, 8);
  args[0].kind = MFJS_NUMBER;
  CHECK(mfjs_call(js, NULL, mfjs_key(js, "isNaN"), 1, args, &result) == MFJS_OK && result.as.boolean == 1);
  CHECK(eval("(function r() { return r() + 1; })()").kind == -1);
  CHECK(strcmp(mfjs_last_error(js)->message, "too much recursion") == 0);

  /* Host functions */
  object = eval("(g) => g(41, 'kept')").as.object;
  args[0] = (mfjs_value){MFJS_CALLBACK, 0, {0}};
  args[0].as.callback = 1;
  CHECK(mfjs_call(js, object, MFJS_SELF, 1, args, &result) == MFJS_OK && result.as.number == 42);
  args[0].as.callback = 2;
  CHECK(mfjs_call(js, object, MFJS_SELF, 1, args, &result) == MFJS_ERROR);
  CHECK(mfjs_last_error(js)->host_error == 77);
  CHECK(strcmp(mfjs_last_error(js)->message, "from the host \xce\xb2") == 0);
  mfjs_release(js, object);
  mfjs_collect(js, 1);
  CHECK(released == 2);

  /* Callbacks that never become functions are released, too */
  mfjs_value pair[2] = {text("12x"), {MFJS_CALLBACK, 0, {0}}};
  pair[0].kind = MFJS_BIGINT; /* not a number */
  pair[1].as.callback = 10;
  object = eval("(a, b) => 0").as.object;
  CHECK(mfjs_call(js, object, MFJS_SELF, 2, pair, &result) == MFJS_ERROR);
  mfjs_value odd = {MFJS_RECORD, 1, {0}};
  odd.as.items = &pair[1];
  pair[1].as.callback = 11;
  CHECK(mfjs_call(js, object, MFJS_SELF, 1, &odd, &result) == MFJS_ERROR);
  mfjs_release(js, object);
  object = eval("new Proxy({}, {get() { throw 'no'; }})").as.object;
  pair[1].as.callback = 12;
  CHECK(mfjs_call(js, object, mfjs_key(js, "f"), 1, &pair[1], &result) == MFJS_ERROR);
  pair[1].as.callback = 13;
  CHECK(mfjs_set(js, object, -5, &pair[1]) == MFJS_ERROR); /* no key */
  mfjs_release(js, object);
  CHECK(unconverted == 4);
  CHECK(mfjs_get(js, NULL, 1 << 20, &result) == MFJS_ERROR);
  args[0] = number(1);
  CHECK(mfjs_set(js, NULL, MFJS_SELF, args) == MFJS_ERROR);

  /* A result stays valid through calls that take none, and can be an input of the next one */
  mfjs_object *length_of = eval("(s) => s.length").as.object;
  result = eval("['a', 'x'.repeat(100000)]");
  CHECK(result.kind == MFJS_ARRAY && result.length == 2);
  mfjs_value big = result.as.items[1];
  CHECK(mfjs_set(js, NULL, mfjs_key(js, "held"), &big) == MFJS_OK);
  mfjs_collect(js, 1);
  CHECK(big.length == 100000 && ((const char *)big.as.data)[0] == 'x' && ((const char *)big.as.data)[99999] == 'x');
  CHECK(mfjs_call(js, length_of, MFJS_SELF, 1, &big, &result) == MFJS_OK && result.as.number == 100000);
  mfjs_release(js, length_of);

  /* Scripts cannot fake the id of a host error */
  CHECK(eval("throw {hostError: NaN}").kind == -1 && mfjs_last_error(js)->host_error == 0);
  CHECK(eval("throw {hostError: 2 ** 60}").kind == -1 && mfjs_last_error(js)->host_error == 0);

  /* What a call leaves to do is done when it returns */
  CHECK(eval("Promise.resolve().then(() => { globalThis.settled = true; })").kind == MFJS_OBJECT);
  CHECK(eval("settled").as.boolean == 1);
  eval("globalThis.registry = new FinalizationRegistry((held) => { globalThis.finalized = held; throw 'uncaught'; });"
       "(() => registry.register({}, 'gone'))()");
  mfjs_collect(js, 1);
  result = eval("finalized");
  CHECK(is_text(&result, "gone") && strcmp(printed, "1:uncaught") == 0);

  /* Globals SpiderMonkey itself does not have */
  CHECK(eval("console.warn('w', 1)").kind == MFJS_UNDEFINED && strcmp(printed, "1:w 1") == 0);
  eval("console.log('a\\0b')");
  CHECK(printed_length == 3);
  /* what the prelude passes is a script's to change */
  eval("const join = Array.prototype.join; Array.prototype.join = () => 7; console.log(1); Array.prototype.join = join");
  CHECK(strcmp(printed, "0:7") == 0);
  result = eval("atob('aGk=')");
  CHECK(is_text(&result, "hi"));

  /* WebAssembly: a module that adds its arguments */
  result = eval("new WebAssembly.Instance(new WebAssembly.Module(new Uint8Array(["
                "0, 97, 115, 109, 1, 0, 0, 0, 1, 7, 1, 96, 2, 127, 127, 1, 127, 3, 2, 1, 0, 7, 7, 1, "
                "3, 97, 100, 100, 0, 0, 10, 9, 1, 7, 0, 32, 0, 32, 1, 106, 11]))).exports.add(40, 2)");
  CHECK(result.kind == MFJS_NUMBER && result.as.number == 42);

  /* A loop long enough to be compiled to machine code */
  result = eval("(() => { let sum = 0; for (let i = 0; i < 1e7; i++) { sum = (sum + i * i) % 1000003; } return sum; })()");
  CHECK(result.kind == MFJS_NUMBER);

  /* One engine per thread at a time; the next one starts afresh */
  CHECK(mfjs_create(&host) == NULL);
  eval("globalThis.kept = (f) => f");
  args[0] = (mfjs_value){MFJS_CALLBACK, 0, {0}};
  args[0].as.callback = 1;
  CHECK(mfjs_set(js, NULL, mfjs_key(js, "kept"), args) == MFJS_OK);
  destroying = 1;
  CHECK(mfjs_destroy(js) == MFJS_OK);
  destroying = 0;
  CHECK(released == 3); /* destroying the engine lets go of every host function */
  js = mfjs_create(&host);
  CHECK(js != NULL);
  result = eval("typeof kept");
  CHECK(is_text(&result, "undefined"));
  /* Not destroyed: the process must still exit cleanly */
  printf(failures ? "%d failed\n" : "all passed\n", failures);
  return failures != 0;
}
