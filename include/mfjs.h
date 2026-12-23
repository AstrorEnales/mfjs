/*
 * mfjs: a small C interface to the SpiderMonkey JavaScript engine, for bindings in any
 * language that can call C.
 *
 * Threads. An engine belongs to the thread that created it, and every function except
 * mfjs_release must be called on that thread; from another one it returns
 * MFJS_WRONG_THREAD and does nothing: the callbacks in its values stay the host's. A process may hold several engines, each on a thread
 * of its own; they share nothing. A thread can own one at a time. If it ends without
 * destroying it, the engine takes up memory until the process ends.
 *
 * Processes. An engine does not survive fork(): its helper threads are missing in the child, which
 * waits for them forever as soon as garbage is collected. Create engines after forking.
 *
 * Lifetime of results. Strings and arrays the engine hands out are valid until the next
 * mfjs call that takes a `result` has read its inputs, so a binding converts them at once. Callback arguments
 * are valid until the callback returns. Objects are handles: each one handed out, also
 * inside an array or as a callback argument, must be given back with mfjs_release.
 * Functions are objects.
 *
 * Values passed in are copied before the call returns.
 */
#ifndef MFJS_H
#define MFJS_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  if defined(MFJS_BUILD)
#    define MFJS_API __declspec(dllexport)
#  else
#    define MFJS_API __declspec(dllimport)
#  endif
#else
#  define MFJS_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Increases with every incompatible change to this file. */
#define MFJS_ABI 1

typedef struct mfjs_engine mfjs_engine;
typedef struct mfjs_object mfjs_object;

typedef enum mfjs_status {
  MFJS_OK = 0,
  MFJS_ERROR = 1,       /* a JavaScript exception: see mfjs_last_error */
  MFJS_WRONG_THREAD = 2 /* called on a thread that does not own the engine */
} mfjs_status;

typedef enum mfjs_kind {
  MFJS_UNDEFINED = 0,
  MFJS_NULL = 1,
  MFJS_BOOLEAN = 2,   /* as.boolean */
  MFJS_NUMBER = 3,    /* as.number */
  MFJS_BIGINT = 4,    /* as.data: `length` decimal digits, after a '-' if negative */
  MFJS_LATIN1 = 5,    /* as.data: `length` bytes, one per character */
  MFJS_UTF16 = 6,     /* as.data: `length` 16-bit code units */
  MFJS_UTF8 = 7,      /* as.data: `length` bytes; accepted, never handed out */
  MFJS_OBJECT = 8,    /* as.object: any object without a kind of its own */
  MFJS_FUNCTION = 9,  /* as.object, too; either kind is accepted for both */
  MFJS_ARRAY = 10,    /* as.items: `length` values. Handed out as MFJS_OBJECT within itself and below
                         32 levels. A call fails if its result has more than 2^26 items in all, or 2^20
                         once an array contains itself */
  MFJS_CALLBACK = 11, /* as.callback: a host function; accepted, never handed out */
  MFJS_RECORD = 12,   /* as.items: `length` values, in turn the name and the value of each
                         property of a new plain object, so an even number; accepted, never
                         handed out */

  /* Typed arrays, as.data: `length` elements. Handed out as copies, not accepted. */
  MFJS_INT8S = 16,
  MFJS_UINT8S = 17,
  MFJS_INT16S = 18,
  MFJS_UINT16S = 19,
  MFJS_INT32S = 20,
  MFJS_UINT32S = 21,
  MFJS_INT64S = 22,
  MFJS_UINT64S = 23,
  MFJS_FLOAT32S = 24,
  MFJS_FLOAT64S = 25
} mfjs_kind;

/* 16 bytes: two 32-bit integers, then eight bytes by kind. Strings have no terminator. */
typedef struct mfjs_value {
  int32_t kind;
  int32_t length;
  union {
    int32_t boolean;
    double number;
    const void *data;
    const struct mfjs_value *items;
    mfjs_object *object;
    int64_t callback;
  } as;
} mfjs_value;

/* What a host provides. Any function may be NULL; `context` is passed to each. */
typedef struct mfjs_host {
  void *context;

  /*
   * JavaScript calls the host function passed in as MFJS_CALLBACK with this id. Give the
   * result to mfjs_return and return 0, or give an error to mfjs_throw and return 1.
   * The callback may call the engine. It must not unwind through this frame: no
   * exceptions, no longjmp.
   */
  int32_t (*call)(void *context, int64_t callback, int32_t argc, const mfjs_value *argv);

  /*
   * JavaScript no longer references a host function: called once for every time the id was
   * passed in. It may call the engine, except from within mfjs_destroy.
   */
  void (*released)(void *context, int64_t callback);

  /* console.log and its relatives; standard output or error when NULL. UTF-8. May call the engine. */
  void (*print)(void *context, int32_t is_error, const char *text, size_t length);
} mfjs_host;

/* The failed call's exception, in UTF-8, valid until the next call that fails. host_error ids
   come back as given up to 2^53 in magnitude. */
typedef struct mfjs_error_info {
  const char *name; /* such as "TypeError"; empty if what was thrown is not an Error */
  const char *message;
  const char *stack;
  int64_t host_error; /* the id given to mfjs_throw, or 0 */
} mfjs_error_info;

/* The MFJS_ABI the library was built with. */
MFJS_API int32_t mfjs_abi(void);

/*
 * An engine owned by the calling thread, or NULL if that failed or the thread owns one
 * already. `host` is copied, and may be NULL.
 */
MFJS_API mfjs_engine *mfjs_create(const mfjs_host *host);

/* Destroy the engine and every handle into it. From within a callback, it fails with MFJS_ERROR. */
MFJS_API int32_t mfjs_destroy(mfjs_engine *engine);

MFJS_API const mfjs_error_info *mfjs_last_error(mfjs_engine *engine);

/* Run a script given in UTF-8; `result` is the value of its last expression. */
MFJS_API int32_t mfjs_eval(mfjs_engine *engine, const char *source, size_t length,
                           const char *filename, mfjs_value *result);

/*
 * The key of a property name, given in UTF-8, for the functions below. A name has one key for
 * the engine's lifetime, so a binding looks each name up once, and each takes up memory until the
 * engine is destroyed. Negative on failure: check before use, since -1 is also MFJS_SELF.
 */
MFJS_API int32_t mfjs_key(mfjs_engine *engine, const char *name);

/* Stands for `target` itself instead of one of its properties. */
#define MFJS_SELF (-1)

/* For the functions below, a NULL `target` is the global object. */

MFJS_API int32_t mfjs_get(mfjs_engine *engine, mfjs_object *target, int32_t key,
                          mfjs_value *result);

MFJS_API int32_t mfjs_set(mfjs_engine *engine, mfjs_object *target, int32_t key,
                          const mfjs_value *value);

/* target.key(...argv), or target(...argv) when `key` is MFJS_SELF. */
MFJS_API int32_t mfjs_call(mfjs_engine *engine, mfjs_object *target, int32_t key,
                           int32_t argc, const mfjs_value *argv, mfjs_value *result);

/* function.call(self, ...argv). A NULL `self` is undefined. */
MFJS_API int32_t mfjs_apply(mfjs_engine *engine, mfjs_object *function, mfjs_object *self,
                            int32_t argc, const mfjs_value *argv, mfjs_value *result);

/* new target.key(...argv), or new target(...argv) when `key` is MFJS_SELF. */
MFJS_API int32_t mfjs_construct(mfjs_engine *engine, mfjs_object *target, int32_t key,
                                int32_t argc, const mfjs_value *argv, mfjs_value *result);

/* Give a handle back. From any thread, as long as the engine exists. */
MFJS_API void mfjs_release(mfjs_engine *engine, mfjs_object *object);

/* From within a callback: its result, copied. Without it the callback returns undefined. */
MFJS_API int32_t mfjs_return(mfjs_engine *engine, const mfjs_value *value);

/*
 * From within a callback: the error it fails with, as a UTF-8 message. A non-zero
 * `host_error` comes back in mfjs_error_info if JavaScript does not handle the error.
 */
MFJS_API int32_t mfjs_throw(mfjs_engine *engine, const char *message, int64_t host_error);

/* Collect garbage; `shrink` also returns freed memory to the system. */
MFJS_API int32_t mfjs_collect(mfjs_engine *engine, int32_t shrink);

#ifdef __cplusplus
}
#endif

#endif
