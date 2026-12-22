# mfjs

A small C interface to [SpiderMonkey](https://spidermonkey.dev/), the JavaScript engine of Firefox,
so that any language that can call C can run JavaScript in its own process. This repository has:

- `spidermonkey/`: the script and patches that build SpiderMonkey as a shared library;
- `include/mfjs.h`, `src/`: the C library. The header is the contract, with a stable ABI that
  SpiderMonkey's own C++ interface does not have;
- `python/`: a thin Python extension on top, see its [README](python/README.md).

## Releases

Every [release](https://github.com/AstrorEnales/mfjs/releases) has, for Linux x64 and arm64 (glibc
2.31 or later), macOS 11 or later on x64 and arm64, and Windows x64:

- `mfjs-<version>-<platform>.tar.gz`, `.zip` for Windows: `include/mfjs.h`, the two libraries
  `mfjs` and `mozjs-…`, which have to stay in the same folder, and their licenses;
- `mfjs-<version>-cp311-abi3-<platform>.whl`: the Python extension, one for all versions of Python
  from 3.11 on.

To make one, push `main` and wait until the workflow [Build](.github/workflows/build.yaml) has
passed. That also puts SpiderMonkey into the cache that the release then uses. Then push a tag
`v<version>`, such as `v0.1.0`, or `v0.2.0rc1` for a pre-release. The tag sets the version; no file
contains it. If the build of a tag fails, nothing is published.

## Build

1. Install the tools: `tools/toolchain.sh` on Ubuntu and macOS; on Windows, Visual Studio 2022 with
   its clang tools, LLVM, [Rust](https://rustup.rs) and [MozillaBuild](https://firefox-source-docs.mozilla.org/setup/windows_build.html).
2. Build SpiderMonkey, on Windows in the shell of MozillaBuild and with a short work folder, such as
   `WORK=C:/sm`, because Windows limits the length of paths. It needs git and Python 3.10 or later, downloads
   1 GB and takes a few minutes to an hour, depending on the number of cores:

   ```bash
   bash spidermonkey/build.sh
   ```

3. Build, test and install mfjs, with clang 19 or later. On Windows, replace the first line by
   `cmake -S . -B build -T ClangCL`:

   ```bash
   CC=clang CXX=clang++ cmake -S . -B build
   cmake --build build --config Release
   (cd build && ctest -C Release --output-on-failure)
   cmake --install build --config Release --prefix install
   ```

4. Build the Python extension with any C compiler. It takes mfjs from `install/`, or from the
   folder in `MFJS_DIR`, which can be an unpacked release archive:

   ```bash
   pip wheel --no-deps -w dist ./python
   ```

## SpiderMonkey

`spidermonkey/version` is the commit of [mozilla-firefox/firefox](https://github.com/mozilla-firefox/firefox)
that is built. After changing it, the build stops if a patch no longer fits.

| Patch | |
| --- | --- |
| `build-setup` | builds the shared library outside of Firefox's own build environment |
| `gc-max-bytes` | lifts the 4 GiB limit of the heap; the environment variable `JS_GC_MAX_MB` sets one |
| `decommit-after-alloc-gc` | returns freed memory to the system without a browser's idle-time collections |
| `no-cetcompat` | keeps Windows from ending programs with hardware shadow stacks, such as those of .NET 9 |

## Writing a binding

1. Lay out `mfjs_value` (16 bytes) and convert it both ways. Copy strings and arrays at once: the
   next call into the engine reuses their memory.
2. Wrap each object handle so that the language's garbage collector calls `mfjs_release`, which
   works from any thread.
3. Give `mfjs_create` a `call` function that looks the host function up by its id, catches every
   exception and passes it to `mfjs_throw`; let `released` drop the id. Use every `host_error` id only
   once, since JavaScript can keep an error and throw it again later.
4. Report `MFJS_WRONG_THREAD` as the language's own error.

A host function that JavaScript keeps, and that itself refers to an engine object which keeps that
function, is a cycle neither garbage collector can free. It lasts as long as the engine.

Besides the language itself, scripts have `console`, `atob` and WebAssembly. There are no timers, no
network and no modules. Promises are settled when the outermost call into the engine returns.

## License

mfjs has the [MIT license](LICENSE). SpiderMonkey has the
[Mozilla Public License 2.0](https://www.mozilla.org/MPL/2.0/) and contains code under others; they
come with every release as `spidermonkey-license.html`. The build of SpiderMonkey is derived from
[PythonMonkey](https://github.com/Distributive-Network/PythonMonkey), Copyright (c) 2023-2024
Distributive Corp., MIT license.
