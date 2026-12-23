import array
import copy
import gc
import subprocess
import sys
import threading
import traceback
import weakref

import mfjs
import pytest


@pytest.fixture(scope="module")
def js():
    with mfjs.Engine() as engine:
        yield engine


@pytest.fixture(scope="module")
def identity(js):
    return js.eval("(x) => x")


def on_thread(work):
    """The result of work() on a new thread, or its exception."""
    outcome = []

    def run():
        try:
            outcome.append((work(), None))
        except Exception as e:
            outcome.append((None, e))

    thread = threading.Thread(target=run)
    thread.start()
    thread.join()
    result, error = outcome[0]
    if error:
        raise error
    return result


# ---- Values ----


@pytest.mark.parametrize(
    "value",
    [
        None,
        mfjs.null,
        True,
        False,
        0.0,
        -1.5,
        float("inf"),
        2.0**53,
        "",
        "ASCII",
        "Größe",
        "β 🧪",
        "null \0 character",
        "\ud83e half a pair",
        [],
        [1.0, "a", [None, [True]]],
        mfjs.BigInt(7),
        mfjs.BigInt(-(10**30)),
    ],
)
def test_values_cross_both_ways(identity, value):
    result = identity(value)
    assert result == value
    assert type(result) is type(value)


def test_ints_are_numbers_as_long_as_they_are_exact(js):
    kind = js.eval("(x) => typeof x")
    assert kind(3) == kind(-(2**53)) == "number"
    assert kind(2**53 + 1) == kind(10**30) == kind(mfjs.BigInt(3)) == "bigint"
    assert js.eval("(x) => String(x)")(2**64 + 1) == "18446744073709551617"


def test_dicts_become_plain_objects(js):
    text = js.eval("(x) => JSON.stringify(x)")
    assert text({"b": 1, "ä": [{"c": None}, mfjs.null], "2": ()}) == '{"2":[],"b":1,"ä":[{},null]}'
    with pytest.raises(TypeError, match="keys"):
        text({1: 2})


def test_typed_arrays_become_arrays(js):
    assert js.eval("new Int32Array([7, -8, 9]).subarray(1)") == array.array("i", [-8, 9])
    assert js.eval("new Uint8Array([1, 255])") == array.array("B", [1, 255])
    assert js.eval("new BigUint64Array([2n ** 64n - 1n])") == array.array("Q", [2**64 - 1])
    assert js.eval("new Float32Array([0.5])") == array.array("f", [0.5])
    empty = js.eval("new Float64Array(0)")
    assert (empty.typecode, len(empty)) == ("d", 0)


def test_other_number_types_are_accepted(identity):
    from decimal import Decimal
    from fractions import Fraction

    assert identity(Fraction(1, 4)) == 0.25
    assert identity(Decimal("0.5")) == 0.5


def test_values_that_cannot_cross(js, identity):
    with pytest.raises(TypeError, match="type set"):
        identity({1})
    with pytest.raises(TypeError, match="type object"):
        identity([1, [object()]])
    cyclic = []
    cyclic.append(cyclic)
    with pytest.raises(RecursionError):
        identity(cyclic)
    with pytest.raises(mfjs.Error, match="Symbol"):
        js.eval("Symbol()")
    assert identity(1) == 1


def test_arrays_within_themselves_are_objects(js):
    a = js.eval("(() => { const a = [1]; a.push(a, [a, 2]); return a; })()")
    assert (a[0], a[2][1]) == (1, 2)
    for inner in (a[1], a[2][0]):
        assert isinstance(inner, mfjs.Object)
        assert inner.length == 3
    # The same array twice, but not within itself
    assert js.eval("(() => { const a = [1]; return [a, a]; })()") == [[1], [1]]


def test_arrays_too_large_to_copy(js):
    for source in ("new Array(2 ** 32 - 1)", "[1, [new Array(2 ** 30)]]"):
        with pytest.raises(mfjs.Error, match="too large"):
            js.eval(source)
    assert js.eval("new Array(3)") == [None] * 3


def test_null_is_false_and_not_none():
    assert not mfjs.null
    assert mfjs.null is not None
    assert repr(mfjs.null) == "mfjs.null"


# ---- Objects ----


def test_properties(js):
    o = js.eval("({a: 1, 'b c': 2, 3: 'three', 'ß': 4, __class__: 5})")
    assert (o.a, o["b c"], o[3], o["3"], o.ß, o["__class__"]) == (1, 2, "three", "three", 4, 5)
    assert o.missing is None
    o.a = [1, 2]
    o["d"] = {"e": 1}
    assert o.a == [1, 2]
    assert o.d.e == 1
    with pytest.raises(TypeError):
        del o.a
    with pytest.raises(TypeError):
        o[1.5]
    with pytest.raises(ValueError):
        o["a\0b"]


def test_methods_are_called_on_their_object(js):
    counter = js.eval("({n: 1, add(k) { return this.n += k; }})")
    add = counter.add
    assert add(2) == 3
    counter.add = js.eval("() => 'replaced'")
    assert add(2) == 5  # still the function that was read
    assert counter.add() == "replaced"
    assert js.eval("(f, o) => f === o.f")(js.eval("globalThis.o = {f() {}}").f, js.eval("o"))


def test_functions_and_classes(js):
    assert isinstance(js.eval("Math.max"), mfjs.Function)
    assert not callable(js.eval("({})"))
    point = mfjs.new(js.eval("(class { constructor(x, y) { this.x = x; this.y = y; } })"), 1, "b")
    assert (point.x, point.y) == (1, "b")
    assert mfjs.new(js.eval("globalThis").Map, [["k", 5]]).get("k") == 5
    with pytest.raises(TypeError, match="keyword"):
        js.eval("Math.max")(a=1)
    with pytest.raises(TypeError, match="class"):
        mfjs.new("Map")
    with pytest.raises(mfjs.Error, match="constructor"):
        mfjs.new(js.eval("() => 1"))


def test_objects_keep_their_identity(js):
    o = js.eval("({})")
    assert js.eval("(a, b) => a === b")(o, [o][0])


def test_objects_cannot_be_made_or_copied_by_python(js):
    for make in (mfjs.Object, mfjs.Function, lambda: object.__new__(mfjs.Object)):
        with pytest.raises(TypeError):
            make()
    with pytest.raises(TypeError):
        copy.copy(js.eval("({})"))


# ---- Errors ----


def test_errors_carry_name_message_and_stack(js):
    with pytest.raises(mfjs.Error) as caught:
        js.eval("function f() { null.x; }\nf()", filename="script.js")
    error = caught.value
    assert error.name == "TypeError"
    assert str(error) == "TypeError: " + error.message
    assert "f@script.js:1" in error.stack


def test_anything_can_be_thrown(js):
    with pytest.raises(mfjs.Error, match="^plain β$"):
        js.eval("throw 'plain β'")
    with pytest.raises(mfjs.Error, match="too much recursion"):
        js.eval("(function r() { return r() + 1; })()")


# ---- Callbacks ----


def test_functions_get_the_arguments_they_take(js):
    call = js.eval("(f) => f(1, 2, 3)")
    call_without = js.eval("(f) => f()")

    class Methods:
        def one(self, a):
            return [a]

        @staticmethod
        def two(a, b):
            return [a, b]

        def __call__(self, *args):
            return list(args)

    assert call(lambda: "none") == "none"
    assert call(lambda a, b=0: [a, b]) == [1, 2]
    assert call(lambda *args: list(args)) == [1, 2, 3]
    assert call(lambda a, *rest: [a, list(rest)]) == [1, [2, 3]]
    assert call(Methods().one) == [1]
    assert call(Methods.two) == [1, 2]
    assert call(staticmethod(lambda a, b: [a, b])) == [1, 2]
    assert call(Methods()) == [1, 2, 3]
    assert call(max) == 3
    assert call_without(lambda a, b=0: [a, b]) == [None, 0]
    assert js.eval("(f) => [4, 5].map(f)")(lambda x: x * 2) == [8, 10]


def test_callbacks_can_call_the_engine(js):
    apply = js.eval("(f, x) => f(x) + 1")
    assert apply(lambda x: apply(lambda y: apply(lambda z: z, y), x), 1) == 4


def test_arguments_outlive_calls_made_by_the_callback(js):
    def f(a, b):
        js.eval("'x'.repeat(100000)")
        return a + b

    assert js.eval("(f) => f('left', 'right')")(f) == "leftright"


def test_exceptions_pass_through_javascript(js):
    error = KeyError("mine")

    def fail():
        raise error

    with pytest.raises(KeyError) as caught:
        js.eval("(f) => { f(); }")(fail)
    assert caught.value is error
    assert [frame.name for frame in traceback.extract_tb(error.__traceback__)][-1] == "fail"


def test_javascript_can_handle_exceptions(js):
    def fail():
        raise ValueError("β")

    assert js.eval("(f) => { try { f(); } catch (e) { return e.message; } }")(fail) == "ValueError: β"
    # An error thrown again after its call is over is one of JavaScript
    js.eval("(f) => { try { f(); } catch (e) { globalThis.kept = e; } }")(fail)
    with pytest.raises(mfjs.Error, match="ValueError: β"):
        js.eval("throw kept")
    # Neither may one of another call be mistaken for it
    with pytest.raises(mfjs.Error, match="ValueError: β"):
        js.eval("(f) => { try { f(); } catch { throw kept; } }")(lambda: 1 / 0)


def test_errors_in_promises_do_not_replace_that_of_the_call(js):
    messages = []

    def job():
        try:
            js.eval("throw Error('inner')")
        except mfjs.Error as e:
            messages.append(e.message)

    with pytest.raises(mfjs.Error, match="outer"):
        js.eval("(job) => { Promise.resolve().then(() => job()); throw Error('outer'); }")(job)
    assert messages == ["inner"]


def test_an_exception_keeps_its_own_context(js):
    def fail():
        try:
            1 / 0
        except ZeroDivisionError:
            raise ValueError("inner")

    try:
        raise KeyError("outer")
    except KeyError:
        with pytest.raises(ValueError) as caught:
            js.eval("(f) => f()")(fail)
    assert isinstance(caught.value.__context__, ZeroDivisionError)


def test_a_result_that_cannot_cross_is_an_error(js):
    with pytest.raises(TypeError, match="type set"):
        js.eval("(f) => f()")(lambda: {1})


ITEMS = ["item%d" % i for i in range(3000)]
MAKE_ITEMS = "Array.from({length: 3000}, (_, i) => 'item' + i)"


def test_functions_released_during_a_call_can_call_the_engine(js):
    """Letting go of a Python function can run a __del__ that uses the engine, before the result of
    the call in progress is converted."""
    ran = []

    class UsesEngine:
        def __del__(self):
            ran.append(js.eval("Array(500).fill('overwritten')"))

    def function_with(owner):
        return lambda: owner

    keep = js.eval("(f) => { globalThis.kept = f; }")
    produce = js.eval("() => { const a = []; for (let i = 0; i < 2e5; i++) { a.push({i}); } return %s; }" % MAKE_ITEMS)
    for _ in range(200):
        keep(function_with(UsesEngine()))  # the previous one is garbage now
        before = len(ran)
        assert produce() == ITEMS
        if len(ran) > before:
            break
    else:
        pytest.fail("no function was released during a call")
    js.eval("kept = undefined")


def test_console_output_can_call_the_engine(js, monkeypatch):
    class Writer:
        def write(self, text):
            js.eval("Array(500).fill('overwritten')")

    monkeypatch.setattr(sys, "stdout", Writer())
    assert js.eval("Promise.resolve().then(() => console.log('later')); " + MAKE_ITEMS) == ITEMS


def test_functions_released_during_a_failing_call_leave_its_error(js):
    ran = []

    class FailsInEngine:
        def __del__(self):
            try:
                js.eval("throw new RangeError('from __del__')")
            except mfjs.Error:
                ran.append(1)

    def function_with(owner):
        return lambda: owner

    keep = js.eval("(f) => { globalThis.kept = f; }")
    fail = js.eval("() => { const a = []; for (let i = 0; i < 2e5; i++) { a.push({i}); } null.x; }")
    for _ in range(200):
        keep(function_with(FailsInEngine()))
        before = len(ran)
        with pytest.raises(mfjs.Error, match="^TypeError"):
            fail()
        if len(ran) > before:
            break
    else:
        pytest.fail("no function was released during a call")
    js.eval("kept = undefined")


def test_console_survives_changed_builtins():
    def work():
        with mfjs.Engine() as engine:
            engine.eval("Array.prototype.join = () => 7; console.log(1)")
            return engine.eval("1 + 1")

    assert on_thread(work) == 2


def test_console_writes_to_sys_stdout(js, capsys):
    js.eval("console.log('β', 1); console.error('bad')")
    captured = capsys.readouterr()
    assert (captured.out, captured.err) == ("β 1\n", "bad\n")
    js.eval("console.log('a\\0b')")
    assert capsys.readouterr().out == "a\0b\n"


# ---- Lifetimes ----


def test_python_functions_are_released(js):
    def f():
        pass

    released = weakref.ref(f)
    js.eval("(f) => { f(); }")(f)
    with pytest.raises(TypeError):
        js.eval("(f) => { f(); }")(f, {1})  # never reaches JavaScript
    del f
    js.collect(shrink=True)
    assert released() is None


def test_callbacks_are_released_when_a_nested_value_fails(identity):
    def f():
        pass

    released = weakref.ref(f)
    for value in ([[f, {1}]], [{"a": f, "b": {1}}]):
        with pytest.raises(TypeError, match="type set"):
            identity(value)
    del f, value
    assert released() is None


def test_closing_the_engine_while_arguments_are_converted():
    def work():
        engines = []

        class ClosesTheEngine:
            def __index__(self):
                engines[-1].close()
                return 1

        engines.append(mfjs.Engine())
        with pytest.raises(RuntimeError, match="closed"):
            engines[-1].eval("(x) => x")(lambda: 1, ClosesTheEngine())
        engines.append(mfjs.Engine())
        o = engines[-1].eval("({})")
        with pytest.raises(RuntimeError, match="closed"):
            o.x = ClosesTheEngine()
        with mfjs.Engine() as engine:
            return engine.eval("1 + 1")

    assert on_thread(work) == 2


def test_objects_are_released(js):
    finalized = []
    registry = mfjs.new(js.eval("FinalizationRegistry"), finalized.append)
    register = js.eval("(registry, o) => { registry.register(o, 'gone'); return [o, {o}]; }")
    held = register(registry, js.eval("({})"))
    js.collect(shrink=True)
    js.eval("1")
    assert not finalized
    del held
    js.collect(shrink=True)
    js.eval("1")
    assert finalized == ["gone"]


def test_small_functions_do_not_delay_garbage_collection(js):
    # Once optimized, such a function never checks whether a collection is due
    make = js.eval("(() => { const f = (i) => ({i}); for (let i = 0; i < 1e6; i++) { f(i); } return f; })()")
    finalized = []
    registry = mfjs.new(js.eval("FinalizationRegistry"), finalized.append)
    old = js.eval("({})")
    registry.register(old, "gone")
    js.collect()  # moves it out of the nursery, too
    del old
    for _ in range(10):
        held = [make(i) for i in range(300000)]  # long enough to leave the nursery
        del held
    assert finalized == ["gone"]


def test_garbage_collection_during_conversion(js):
    """Finalizers that call the engine must not disturb a result that is being converted."""

    class Cycle:
        def __init__(self):
            self.me = self

        def __del__(self):
            js.eval("Array(50).fill('overwritten')")

    make = js.eval("() => Array.from({length: 3000}, (_, i) => ['item' + i])")
    for _ in range(5):
        for _ in range(20):
            Cycle()
        assert make() == [["item%d" % i] for i in range(3000)]
    gc.collect()


def test_objects_released_on_another_thread(js):
    objects = js.eval("Array.from({length: 1000}, () => ({}))")
    on_thread(objects.clear)
    assert js.eval("1") == 1


def test_a_closed_engine():
    def work():
        engine = mfjs.Engine()
        o = engine.eval("({})")
        with pytest.raises(RuntimeError, match="calls"):
            engine.eval("(f) => f()")(engine.close)
        engine.close()
        engine.close()
        with pytest.raises(RuntimeError, match="closed"):
            o.x
        with pytest.raises(RuntimeError, match="closed"):
            engine.eval("1")
        with mfjs.Engine() as second:
            return second.eval("typeof kept")

    assert on_thread(work) == "undefined"


# ---- Threads ----


def test_a_thread_has_one_engine(js):
    with pytest.raises(RuntimeError, match="one at a time"):
        mfjs.Engine()


def test_an_engine_belongs_to_its_thread(js, identity):
    o = js.eval("({})")
    for use in (lambda: js.eval("1"), lambda: o.x, lambda: identity(1), js.close):
        with pytest.raises(RuntimeError, match="another thread"):
            on_thread(use)

    def pass_to_another_engine():
        with mfjs.Engine() as other:
            other.eval("(x) => x")(o)

    with pytest.raises(ValueError, match="another engine"):
        on_thread(pass_to_another_engine)


def test_other_threads_run_while_javascript_does(js):
    """Two engines that wait for each other finish only if both run at the same time."""
    ping, pong = threading.Event(), threading.Event()

    def other():
        with mfjs.Engine() as engine:
            return engine.eval("(ping, pong) => { while (!ping()) {} pong(); return 'met'; }")(ping.is_set, pong.set)

    result = []
    thread = threading.Thread(target=lambda: result.append(other()))
    thread.start()
    # No callback here until the loop ends, so only a released GIL lets the other thread in
    js.eval("(ping, f) => { ping(); const end = Date.now() + 500; while (Date.now() < end) {} f(); }")(
        ping.set, lambda: result.append(pong.is_set())
    )
    thread.join()
    assert sorted(result, key=str) == [True, "met"]


def test_an_engine_left_behind_by_its_thread():
    engine = on_thread(mfjs.Engine)
    with pytest.raises(RuntimeError, match="another thread"):
        engine.eval("1")
    with pytest.warns(ResourceWarning):
        del engine


def test_the_process_ends_cleanly_with_an_engine_left_behind():
    code = """if True:
        import mfjs, threading
        kept = []
        thread = threading.Thread(target=lambda: kept.append(mfjs.Engine().eval("({})")))
        thread.start()
        thread.join()
        """
    assert subprocess.run([sys.executable, "-c", code], capture_output=True).returncode == 0


@pytest.mark.parametrize("ending", ["", "engine.close()", "import sys; sys.exit(3)", "del engine, o, f"])
def test_the_process_ends_cleanly(ending):
    code = "import mfjs\nengine = mfjs.Engine()\no = engine.eval('globalThis')\nf = lambda: 1\no.f = f\nassert o.f() == 1\n"
    done = subprocess.run([sys.executable, "-X", "dev", "-c", code + ending], capture_output=True, text=True)
    assert (done.returncode, done.stderr) == (3 if "exit" in ending else 0, "")
