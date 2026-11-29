import sys
from setuptools import setup, Extension

if sys.platform == "win32":
    compile_args = ["/O2", "/openmp"]
    link_args = []
else:
    compile_args = ["-O3", "-fopenmp"]
    link_args = ["-fopenmp"]

ext = Extension(
    "smartdither_c",
    sources=["smartdither_c.c"],
    extra_compile_args=compile_args,
    extra_link_args=link_args,
)

setup(
    name="smart-dither",
    version="7.5.0",
    description="Fast C/OpenMP 1-bit document binarization and structure-aware halftoning",
    ext_modules=[ext],
)
