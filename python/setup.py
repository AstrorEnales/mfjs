"""Build the extension against an mfjs installation and put the libraries next to it.

Environment variables:
    MFJS_DIR             the installation, an unpacked release archive or what `cmake --install`
                         made; ../install by default
    MFJS_VERSION         the version of the wheel
    MFJS_WHEEL_PLATFORM  its platform tag, such as manylinux_2_31_x86_64, if not this system's own
"""

import os
import shutil
import sys
from pathlib import Path

from setuptools import Extension, setup
from setuptools.command.build_ext import build_ext

MFJS = Path(os.environ.get("MFJS_DIR") or Path(__file__).resolve().parent.parent / "install").resolve()

# Where the extension finds the libraries; Windows looks in its folder anyway
RPATH = {"linux": ["-Wl,-rpath,$ORIGIN"], "darwin": ["-Wl,-rpath,@loader_path"]}


class BuildExtension(build_ext):
    def run(self):
        if not (MFJS / "include" / "mfjs.h").is_file():
            raise SystemExit(f"There is no mfjs installation in {MFJS}: set MFJS_DIR.")
        super().run()
        package = Path(self.get_ext_fullpath("mfjs._mfjs")).parent
        for library in [*MFJS.glob("bin/*.dll"), *MFJS.glob("lib/*.so"), *MFJS.glob("lib/*.dylib")]:
            shutil.copy2(library, package)
        shutil.copytree(MFJS / "licenses", package / "licenses", dirs_exist_ok=True)


wheel = {"py_limited_api": "cp311"}
if os.environ.get("MFJS_WHEEL_PLATFORM"):
    wheel["plat_name"] = os.environ["MFJS_WHEEL_PLATFORM"]

setup(
    version=os.environ.get("MFJS_VERSION") or "0.0.0.dev0",
    package_dir={"": "src"},
    packages=["mfjs"],
    package_data={"mfjs": ["__init__.pyi", "py.typed"]},
    include_package_data=False,
    ext_modules=[
        Extension(
            "mfjs._mfjs",
            ["src/mfjs/_mfjs.c"],
            include_dirs=[str(MFJS / "include")],
            library_dirs=[str(MFJS / "lib")],
            libraries=["mfjs"],
            extra_link_args=RPATH.get(sys.platform, []),
            py_limited_api=True,
        )
    ],
    cmdclass={"build_ext": BuildExtension},
    options={"bdist_wheel": wheel},
)
