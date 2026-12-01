/*
 * Freestanding double-precision math for Mach test modules.
 *
 * Copyright (C) 2026 Free Software Foundation
 *
 * This program is free software ; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY ; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with the program ; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 *
 * Test modules are built -ffreestanding -nolibc, so there is no libm.
 * This header supplies the handful of functions the llama port needs:
 * sqrt, exp, log, sin, cos, pow and scalbn.  Each is plain C over IEEE
 * 754 doubles: argument reduction followed by a short power series.
 * They are accurate to a few units in the last place over the ranges
 * documented on each function, not correctly rounded.
 */

#ifndef _LLAMA_LMATH_H_
#define _LLAMA_LMATH_H_

#include <stdint.h>

typedef union {
	double d;
	uint64_t u;
} lm_bits_t;

static inline double lm_from_bits(uint64_t u)
{
	lm_bits_t b;

	b.u = u;
	return b.d;
}

static inline uint64_t lm_to_bits(double d)
{
	lm_bits_t b;

	b.d = d;
	return b.u;
}

#define LM_INFINITY	lm_from_bits(0x7ff0000000000000ULL)
#define LM_NAN		lm_from_bits(0x7ff8000000000000ULL)

/* ln 2 split so that k * LM_LN2_HI is exact for |k| < 2^21. */
#define LM_LN2_HI	6.93147180369123816490e-01
#define LM_LN2_LO	1.90821492927058770002e-10
#define LM_INV_LN2	1.44269504088896338700e+00

/* pi/2 in three 33-bit pieces plus a tail; n * LM_PIO2_1 is exact for
   |n| < 2^20. */
#define LM_PIO2_1	1.57079632673412561417e+00
#define LM_PIO2_2	6.07710050630396597660e-11
#define LM_PIO2_3	2.02226624871116645580e-21
#define LM_PIO2_3T	8.47842766036889956997e-32
#define LM_INV_PIO2	6.36619772367581382433e-01

#define LM_SQRT2	1.41421356237309514547e+00

static inline int lm_isnan(double x)
{
	return (lm_to_bits(x) & 0x7fffffffffffffffULL) > 0x7ff0000000000000ULL;
}

static inline int lm_isinf(double x)
{
	return (lm_to_bits(x) & 0x7fffffffffffffffULL) == 0x7ff0000000000000ULL;
}

static inline double lm_fabs(double x)
{
	return lm_from_bits(lm_to_bits(x) & 0x7fffffffffffffffULL);
}

/* x * 2^n, saturating to infinity or zero. */
static inline double lm_scalbn(double x, int n)
{
	if (n > 1023) {
		x *= 0x1p1023;
		n -= 1023;
		if (n > 1023) {
			x *= 0x1p1023;
			n -= 1023;
			if (n > 1023)
				n = 1023;
		}
	} else if (n < -1022) {
		/* Scale by 2^-969 (= 2^-1022 * 2^53) so the intermediate
		   stays normal and the final multiply rounds once. */
		x *= 0x1p-969;
		n += 969;
		if (n < -1022) {
			x *= 0x1p-969;
			n += 969;
			if (n < -1022)
				n = -1022;
		}
	}
	return x * lm_from_bits((uint64_t) (0x3ff + n) << 52);
}

/* Square root by Newton iteration.  NaN for negative input. */
static inline double lm_sqrt(double x)
{
	double y;
	int scaled = 0;
	int i;

	if (lm_isnan(x))
		return x;
	if (x < 0.0)
		return LM_NAN;
	if (x == 0.0 || lm_isinf(x))
		return x;
	if (x < 0x1p-1022) {		/* subnormal: renormalize */
		x *= 0x1p108;
		scaled = 1;
	}
	/* Halving the biased exponent gives an estimate within a few
	   percent; five Newton steps square that error down to rounding. */
	y = lm_from_bits((lm_to_bits(x) >> 1) + 0x1ff8000000000000ULL);
	for (i = 0; i < 5; i++)
		y = 0.5 * (y + x / y);
	if (scaled)
		y *= 0x1p-54;
	return y;
}

/* e^x.  Overflows to infinity above ~709.78, underflows to 0 below
   ~-745.13. */
static inline double lm_exp(double x)
{
	double r, p;
	int k, i;

	if (lm_isnan(x))
		return x;
	if (x > 709.782712893384)
		return LM_INFINITY;
	if (x < -745.133219101941)
		return 0.0;

	/* x = k ln 2 + r with |r| <= ln 2 / 2. */
	k = (int) (x * LM_INV_LN2 + (x < 0.0 ? -0.5 : 0.5));
	r = (x - (double) k * LM_LN2_HI) - (double) k * LM_LN2_LO;

	/* Taylor series to r^13 / 13!; the next term is below 5e-18. */
	p = 1.0;
	for (i = 13; i >= 1; i--)
		p = 1.0 + p * r / (double) i;

	return lm_scalbn(p, k);
}

/* Natural logarithm.  NaN for negative input, -infinity for zero. */
static inline double lm_log(double x)
{
	uint64_t u;
	double m, s, s2, acc;
	int e = 0;
	int j;

	if (lm_isnan(x))
		return x;
	if (x < 0.0)
		return LM_NAN;
	if (x == 0.0)
		return -LM_INFINITY;
	if (lm_isinf(x))
		return x;
	if (x < 0x1p-1022) {		/* subnormal: renormalize */
		x *= 0x1p54;
		e = -54;
	}

	/* x = m 2^e with m in (sqrt(1/2), sqrt(2)]. */
	u = lm_to_bits(x);
	e += (int) ((u >> 52) & 0x7ff) - 1023;
	m = lm_from_bits((u & 0x000fffffffffffffULL) | 0x3ff0000000000000ULL);
	if (m > LM_SQRT2) {
		m *= 0.5;
		e++;
	}

	/* ln m = 2 atanh(s), s = (m - 1) / (m + 1), |s| <= 0.1716.
	   Series to s^21 / 21; the next term is below 1e-18 relative. */
	s = (m - 1.0) / (m + 1.0);
	s2 = s * s;
	acc = 1.0 / 21.0;
	for (j = 19; j >= 1; j -= 2)
		acc = acc * s2 + 1.0 / (double) j;

	return (double) e * LM_LN2_HI + (2.0 * s * acc + (double) e * LM_LN2_LO);
}

/* Reduce x modulo pi/2; returns the remainder in [-pi/4, pi/4] and the
   quadrant (0..3).  Accurate to rounding for |x| < 1.6e6. */
static inline double lm_rem_pio2(double x, int *quadrant)
{
	double fn;
	int n;

	fn = x * LM_INV_PIO2;
	n = (int) (fn + (fn < 0.0 ? -0.5 : 0.5));
	fn = (double) n;
	*quadrant = n & 3;
	return ((x - fn * LM_PIO2_1) - fn * LM_PIO2_2)
	       - (fn * LM_PIO2_3 + fn * LM_PIO2_3T);
}

/* sin r for |r| <= pi/4: Taylor series to r^19 / 19!. */
static inline double lm_ksin(double r)
{
	double r2 = r * r;
	double acc = 1.0;
	int i;

	for (i = 19; i >= 3; i -= 2)
		acc = 1.0 - acc * r2 / (double) ((i - 1) * i);
	return r * acc;
}

/* cos r for |r| <= pi/4: Taylor series to r^20 / 20!. */
static inline double lm_kcos(double r)
{
	double r2 = r * r;
	double acc = 1.0;
	int i;

	for (i = 20; i >= 2; i -= 2)
		acc = 1.0 - acc * r2 / (double) ((i - 1) * i);
	return acc;
}

/* sin x.  NaN for infinite input or |x| >= 2^30. */
static inline double lm_sin(double x)
{
	double r;
	int q;

	if (lm_isnan(x) || lm_fabs(x) >= 0x1p30)
		return LM_NAN;
	r = lm_rem_pio2(x, &q);
	switch (q) {
	case 0:
		return lm_ksin(r);
	case 1:
		return lm_kcos(r);
	case 2:
		return -lm_ksin(r);
	default:
		return -lm_kcos(r);
	}
}

/* cos x.  NaN for infinite input or |x| >= 2^30. */
static inline double lm_cos(double x)
{
	double r;
	int q;

	if (lm_isnan(x) || lm_fabs(x) >= 0x1p30)
		return LM_NAN;
	r = lm_rem_pio2(x, &q);
	switch (q) {
	case 0:
		return lm_kcos(r);
	case 1:
		return -lm_ksin(r);
	case 2:
		return -lm_kcos(r);
	default:
		return lm_ksin(r);
	}
}

/* x^y for x > 0, computed as exp(y ln x).  A zero base gives 0, 1 or
   infinity by the sign of y; a negative base gives NaN. */
static inline double lm_pow(double x, double y)
{
	if (y == 0.0)
		return 1.0;
	if (lm_isnan(x) || lm_isnan(y))
		return LM_NAN;
	if (x < 0.0)
		return LM_NAN;
	if (x == 0.0)
		return y > 0.0 ? 0.0 : LM_INFINITY;
	return lm_exp(y * lm_log(x));
}

#endif /* _LLAMA_LMATH_H_ */
