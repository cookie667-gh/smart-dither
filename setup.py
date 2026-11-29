import sys
from setuptools import setup, Extension
import numpy as np

if sys.platform == "win32":
    compile_args = ["/O2", "/openmp"]
    link_args = []
else:
    compile_args = ["-O3", "-fopenmp"]
    link_args = ["-fopenmp"]

module = Extension(
    "smartdither_c",
    sources=["smartdither_c.c"],
    include_dirs=[np.get_include()],
    extra_compile_args=compile_args,
    extra_link_args=link_args,
)

setup(
    name="smartdither_c",
    version="3.0.0",
    description="OpenMP Multi-Core C Kernels fuer Smart Dither",
    ext_modules=[module],
)
