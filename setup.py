"""Setuptools build script that compiles libhml_py_bridge.so via CMake."""
from __future__ import annotations

import os
import pathlib
import shutil
import subprocess
import sys

from setuptools import Extension, find_packages, setup
from setuptools.command.build_ext import build_ext


class CMakeExtension(Extension):
    def __init__(self, name: str) -> None:
        super().__init__(name, sources=[])


class CMakeBuild(build_ext):
    def build_extension(self, ext: CMakeExtension) -> None:
        repo_root = pathlib.Path(__file__).resolve().parent
        build_temp = pathlib.Path(self.build_temp).resolve() / "cmake_build"
        build_temp.mkdir(parents=True, exist_ok=True)

        cmake_args = [
            "cmake",
            "-S",
            str(repo_root),
            "-B",
            str(build_temp),
            "-DCMAKE_BUILD_TYPE=Release",
            "-DHML_BUILD_TESTS=OFF",
            "-DHML_INSTALL=OFF",
            "-DHML_BUILD_SHARED=OFF",
        ]
        subprocess.run(cmake_args, check=True)

        jobs = str(os.cpu_count() or 2)
        subprocess.run(
            ["cmake", "--build", str(build_temp), "--target", "hml_py_bridge", "-j", jobs],
            check=True,
        )

        built_lib = build_temp / "examples" / "holoscan_operator" / "libhml_py_bridge.so"
        if not built_lib.exists():
            raise RuntimeError(f"Expected CMake artifact not found: {built_lib}")

        ext_dest = pathlib.Path(self.get_ext_fullpath(ext.name)).resolve()
        lib_dir = ext_dest.parent / "_lib"
        lib_dir.mkdir(parents=True, exist_ok=True)
        shutil.copy2(built_lib, lib_dir / "libhml_py_bridge.so")

        # Also drop a copy inside python/host_mcu_lite/_lib for editable installs
        if self.inplace:
            inplace_dir = repo_root / "python" / "host_mcu_lite" / "_lib"
            inplace_dir.mkdir(parents=True, exist_ok=True)
            shutil.copy2(built_lib, inplace_dir / "libhml_py_bridge.so")

    def get_outputs(self) -> list[str]:
        outputs: list[str] = []
        for ext in self.extensions:
            ext_dest = pathlib.Path(self.get_ext_fullpath(ext.name)).resolve()
            outputs.append(str(ext_dest.parent / "_lib" / "libhml_py_bridge.so"))
        return outputs

    def copy_extensions_to_source(self) -> None:
        # Handled explicitly in build_extension() when self.inplace is True.
        return


if sys.platform != "linux":
    # Pure Python helpers (send_hml_udp_frame, crc16_ccitt) still install;
    # native libhml_py_bridge.so is currently Linux-only.
    ext_modules = []
else:
    ext_modules = [CMakeExtension("host_mcu_lite._hml_py_bridge")]

setup(
    packages=find_packages(where="python"),
    package_dir={"": "python"},
    ext_modules=ext_modules,
    cmdclass={"build_ext": CMakeBuild},
    options={"build": {"build_base": "build_py"}},
    package_data={"host_mcu_lite": ["_lib/*.so"]},
    include_package_data=True,
    zip_safe=False,
)
