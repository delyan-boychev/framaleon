// SPDX-License-Identifier: GPL-3.0-or-later
// Which vector instructions the CPU code may use: FRAMALEON_SSE2, FRAMALEON_NEON or neither. A file that defines
// FRAMALEON_NO_SIMD first gets the plain loops (tests/scene_cut_scalar.cpp).
#pragma once

#if defined(FRAMALEON_NO_SIMD)
#elif defined(__SSE2__) || defined(_M_X64)
#define FRAMALEON_SSE2 1
#include <emmintrin.h>
#elif defined(__aarch64__) && defined(__ARM_NEON)
#define FRAMALEON_NEON 1
#include <arm_neon.h>
#endif
