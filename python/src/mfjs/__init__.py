"""The SpiderMonkey JavaScript engine for Python.

    import mfjs

    engine = mfjs.Engine()
    counter = engine.eval("({n: 0, add(k) { return this.n += k; }})")
    counter.add(2)   # 2.0
    counter.n        # 2.0
"""

from ._mfjs import BigInt, Engine, Error, Function, Null, Object, new, null

__all__ = ["BigInt", "Engine", "Error", "Function", "Null", "Object", "new", "null"]
