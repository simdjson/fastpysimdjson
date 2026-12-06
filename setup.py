import glob

from setuptools import setup, Extension
from setuptools.command.build_ext import build_ext

# SIMDJSON_ENABLE_NAN_INF: accept NaN/Infinity (any case of nan, inf,
# and infinity). Off in the amalgamation unless the build defines it.
DEFINES = [("NDEBUG", None), ("SIMDJSON_ENABLE_NAN_INF", "1"),
           ("SIMDJSON_MSGPACK_EXTERNAL_ZMIJ", "1")]

# gzip and zstd (src/compressed.h): libdeflate reads and writes gzip, and
# zstd's library (vendor/zstd: lib/ of zstd 1.5.7) zstd. They are C, compiled
# apart from the C++ (BuildExt) with their symbols hidden, so that another
# libdeflate or libzstd in the process cannot take their place. zstd is built
# without its threads (fastsimdjson runs its own, a frame each), its assembly,
# its legacy formats and its tracing.
C_SOURCES = (sorted(glob.glob("vendor/zstd/*/*.c")) +
             ["vendor/libdeflate/lib/deflate_decompress.c",
              "vendor/libdeflate/lib/gzip_decompress.c",
              "vendor/libdeflate/lib/deflate_compress.c",
              "vendor/libdeflate/lib/gzip_compress.c", "vendor/libdeflate/lib/crc32.c",
              "vendor/libdeflate/lib/utils.c", "vendor/libdeflate/lib/x86/cpu_features.c",
              "vendor/libdeflate/lib/arm/cpu_features.c"])
C_DEFINES = [("ZSTDLIB_VISIBLE", ""), ("ZSTDERRORLIB_VISIBLE", ""),
             ("LIBDEFLATE_EXPORT_SYM", "")]
ZSTD_DEFINES = [("ZSTD_DISABLE_ASM", "1"), ("ZSTD_LEGACY_SUPPORT", "0"), ("ZSTD_TRACE", "0"),
                ("XXH_NAMESPACE", "ZSTD_")]

ext = Extension(
    "fastsimdjson",
    # src/fastsimdjson.cpp includes vendor/simdjson.cpp (a unity build).
    # vendor/simdjson_arrow.cpp (NDJSON to Arrow and back) also holds zmij, which
    # writes the floats of dumps and dumpb (declared in vendor/zmij.h).
    # vendor/simdjson_msgpack.cpp (JSON to MessagePack and back) uses that zmij
    # too (SIMDJSON_MSGPACK_EXTERNAL_ZMIJ). src/arrow_unit.cpp and
    # src/msgpack_unit.cpp compile them with pyconfig.h, as Python.h does for
    # src/fastsimdjson.cpp: simdjson must see the same _REENTRANT in every file.
    sources=["src/fastsimdjson.cpp", "vendor/simdutf.cpp", "src/arrow_unit.cpp",
             "src/msgpack_unit.cpp"],
    depends=["src/typed.h", "vendor/simdjson.cpp", "vendor/simdjson.h", "vendor/simdutf.h",
             "vendor/zmij.h", "vendor/simdjson_arrow.cpp", "vendor/simdjson_arrow.h",
             "vendor/simdjson_msgpack.cpp", "vendor/simdjson_msgpack.h", "src/compressed.h",
             "vendor/zstd/zstd.h", "vendor/libdeflate/libdeflate.h"],
    include_dirs=["vendor", "vendor/libdeflate", "vendor/zstd"],
    language="c++",
    define_macros=DEFINES + C_DEFINES,
)


class BuildExt(build_ext):
    def build_extensions(self):
        msvc = self.compiler.compiler_type == "msvc"
        args = ["/std:c++17", "/O2", "/EHsc", "/utf-8"] if msvc else ["-std=c++17", "-O3"]
        # libdeflate uses C11 atomics (stdatomic.h), which MSVC only has with /std:c11.
        cargs = (["/O2", "/std:c11", "/experimental:c11atomics"] if msvc
                 else ["-O3", "-fvisibility=hidden", "-Wno-sign-compare"])
        objects = self.compiler.compile(
            C_SOURCES, output_dir=self.build_temp,
            macros=[("NDEBUG", None)] + C_DEFINES + ZSTD_DEFINES,
            include_dirs=["vendor", "vendor/libdeflate", "vendor/zstd"], extra_postargs=cargs,
            depends=C_SOURCES)
        for e in self.extensions:
            e.extra_compile_args = args
            e.extra_objects = objects
        super().build_extensions()


# src/fastsimdjson-stubs: the type information (PEP 561), a stub-only package
# that type checkers read and Python never imports. (With package_dir, an
# in-place build still puts the extension in src/.)
setup(ext_modules=[ext], cmdclass={"build_ext": BuildExt},
      packages=["fastsimdjson-stubs"], package_dir={"": "src"},
      package_data={"fastsimdjson-stubs": ["__init__.pyi"]})
