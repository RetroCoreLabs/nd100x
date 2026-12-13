/*
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * nd_printf.h - ND_PRINTF_FUNC, the format check for a printf-style function, the same on every
 * host and compiler.
 *
 * ND_PRINTF_FUNC(f, a): argument f of the function is a printf format and the values start at
 * argument a (a = 0 for a va_list function), so the compiler checks every call. The function
 * must hand the format to the C library (vsnprintf, vfprintf).
 *
 * On MinGW GCC the plain "printf" check is the one for Microsoft's msvcrt printf, which has no
 * %zu, %lld or %hhu. nd100x is built there with __USE_MINGW_ANSI_STDIO=1 (CMakeLists.txt), so
 * the C library printf is MinGW's own C99 one, and "gnu_printf" is the check that matches it.
 */
#ifndef ND_PRINTF_H
#define ND_PRINTF_H

#if defined(__GNUC__) && defined(_WIN32) && !defined(__clang__)
#define ND_PRINTF_FUNC(f, a) __attribute__((format(gnu_printf, f, a)))
#elif defined(__GNUC__) || defined(__clang__)
#define ND_PRINTF_FUNC(f, a) __attribute__((format(printf, f, a)))
#else
#define ND_PRINTF_FUNC(f, a)
#endif

#endif /* ND_PRINTF_H */
