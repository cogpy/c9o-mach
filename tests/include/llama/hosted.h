/*
 * Lets the llama tests build either as Mach test modules or, with
 * -DLLAMA_HOST_TEST, as ordinary host programs.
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
 * The host build needs no kernel, no QEMU and no cross tools, so the
 * portable legs of each test can run anywhere a C compiler does.
 * scripts/validate-llama.sh uses it.
 */

#ifndef _LLAMA_HOSTED_H_
#define _LLAMA_HOSTED_H_

#ifdef LLAMA_HOST_TEST

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT(cond, msg) do {						\
    if (!(cond))							\
      {									\
        printf("%s:%d: %s failed: %s\n",				\
               __FILE__, __LINE__, #cond, (msg));			\
        exit(1);							\
      }									\
  } while (0)

#else

#include <testlib.h>

#endif

#include <llama/lmath.h>

/* Equal to a relative tolerance, absolute below magnitude 1. */
static inline int ll_test_near(double got, double want, double tol)
{
	double diff = lm_fabs(got - want);
	double mag = lm_fabs(want);

	return diff <= tol * (mag > 1.0 ? mag : 1.0);
}

/* printf here has no floating-point conversions: show millionths. */
static inline long ll_test_micro(double x)
{
	return (long) (x * 1.0e6);
}

#endif /* _LLAMA_HOSTED_H_ */
