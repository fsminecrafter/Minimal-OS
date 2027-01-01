#ifndef FGPU_SIMD_H
#define FGPU_SIMD_H

// AVX2 for FarcadeGL's own C code. Only for functions between FGPU_AVX2_BEGIN and
// FGPU_AVX2_END, which may run only where fgpu_jit_cpu_support() has FGPU_JIT_CPU_AVX2.
// No FMA: results must equal those of the plain code, bit for bit.

#define _MM_MALLOC_H_INCLUDED   // the intrinsics' allocation functions need a C library
#include <immintrin.h>

#define FGPU_AVX2_BEGIN _Pragma("GCC push_options") _Pragma("GCC target(\"avx2\")")
#define FGPU_AVX2_END _Pragma("GCC pop_options")

#endif
