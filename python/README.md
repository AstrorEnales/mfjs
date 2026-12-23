# mfjs for Python

The [SpiderMonkey](https://spidermonkey.dev/) JavaScript engine in Python, through the C library
[mfjs](https://github.com/AstrorEnales/mfjs). Wheels contain everything they need.

```python
import mfjs

engine = mfjs.Engine()
counter = engine.eval("({n: 0, add(k) { return this.n += k; }})")
counter.add(2)                                         # 2.0
counter.n = 10
engine.eval("(items, f) => items.map(f)")([1, 2], lambda x: x * 2)   # [2.0, 4.0]
mfjs.new(engine.eval("Map"), [["a", 1]]).get("a")      # 1.0
```

## Values

| Python | JavaScript |
| --- | --- |
| `None` | `undefined` |
| `mfjs.null` | `null` |
| `bool`, `str` | the same |
| `float`, `int` up to ±2<sup>53</sup> | a number; numbers always come back as `float` |
| larger `int`, `mfjs.BigInt` | a BigInt; comes back as `mfjs.BigInt`, a subclass of `int`. Both ways up to Python's limit for converting `int` to text, 4300 digits unless `sys.set_int_max_str_digits` changes it |
| `list`, `tuple` | a new array; arrays come back as a new `list` |
| `dict` with string keys | a new plain object |
| a function or other callable | a function |
| `array.array` | what typed arrays come back as; not accepted |
| `mfjs.Object`, `mfjs.Function` | any other object or function, not copied |

- `object.name` and `object["name"]` read and set properties; one that does not exist is `None`. Names
  like `__class__` need the brackets. The engine keeps every name used this way until it is closed, so
  for many different names, such as the indices of a large object, call a JavaScript function instead.
- A function read from an object is called as its method: `counter.add(2)` has `this`.
- Every read makes a new Python object, so `==` does not tell whether two are the same JavaScript
  object. JavaScript's `===` does.
- Python functions get as many arguments as they take, since JavaScript often passes more: `map` calls
  `f(item, index, array)`. Other callables, such as built-in functions, get all.

## Errors

An error thrown by JavaScript is raised as `mfjs.Error`, with its `name`, `message` and `stack`. An
exception raised by a Python function that JavaScript calls passes through JavaScript, which can catch
it, and arrives as the same exception.

## Threads

An engine belongs to the thread that creates it, and a thread can have one at a time. While `eval` or a
JavaScript function runs, other Python threads run too, so engines on several threads work in
parallel. Reading and setting properties does not let them run meanwhile, so getters and setters
should be short. Close an engine on its own thread, with `engine.close()` or
`with mfjs.Engine() as engine:`; the main thread's is closed when Python ends.

An engine does not work in a forked process: it waits forever as soon as it collects garbage. Before
version 3.14, `multiprocessing` forks on Linux, so choose another way there:
`multiprocessing.set_start_method("spawn")`.
