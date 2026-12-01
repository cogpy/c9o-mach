/*
 * LLaMA Core Test
 * Exercises the building blocks of the llama port on bare Mach, each
 * on its own: the freestanding math functions, the tensor operations
 * with every supported weight type, the GGUF parser, the tokenizer and
 * the samplers.  tests/test-llama-model.c covers them assembled into a
 * model.  See docs/llama-inference.md and tests/include/llama.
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
 */

#include <llama/hosted.h>

#include <llama/lmath.h>
#include <llama/tensor.h>
#include <llama/gguf.h>
#include <llama/tokenizer.h>
#include <llama/sampler.h>
#include <llama/fixture.h>
#include <llama/expect.h>

/* The math functions are good to a few units in the last place. */
#define MTOL	1.0e-14
/* Values that pass through several of them. */
#define TOL	1.0e-12

static int near(double got, double want)
{
	return ll_test_near(got, want, TOL);
}

static int mnear(double got, double want)
{
	return ll_test_near(got, want, MTOL);
}

static int bytes_eq(const char *a, const char *b, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		if (a[i] != b[i])
			return 0;
	return 1;
}

/* Leg 1: freestanding math against libm's values. */
static void test_math_leg(void)
{
	ASSERT(lm_sqrt(4.0) == 2.0 && lm_sqrt(1.0e10) == 1.0e5, "sqrt exact");
	ASSERT(mnear(lm_sqrt(2.0), 1.4142135623730951), "sqrt 2");
	ASSERT(mnear(lm_sqrt(1.0e-300) * 1.0e150, 1.0), "sqrt small");
	ASSERT(lm_sqrt(0.0) == 0.0 && lm_isinf(lm_sqrt(LM_INFINITY)), "sqrt ends");
	ASSERT(lm_isnan(lm_sqrt(-1.0)), "sqrt negative");
	ASSERT(mnear(lm_sqrt(5.0e-324) * 1.0e162, 2.2227587494850775),
	       "sqrt subnormal");

	ASSERT(lm_exp(0.0) == 1.0, "exp 0");
	ASSERT(mnear(lm_exp(1.0), 2.718281828459045), "exp 1");
	ASSERT(mnear(lm_exp(-1.0), 0.36787944117144233), "exp -1");
	ASSERT(mnear(lm_exp(10.0), 22026.465794806718), "exp 10");
	ASSERT(mnear(lm_exp(700.0) * 1.0e-304, 1.0142320547350045), "exp 700");
	ASSERT(mnear(lm_exp(-700.0) * 1.0e305, 9.85967654375977), "exp -700");
	ASSERT(lm_isinf(lm_exp(710.0)) && lm_exp(-746.0) == 0.0, "exp range");
	ASSERT(lm_exp(-LM_INFINITY) == 0.0 && lm_isnan(lm_exp(LM_NAN)),
	       "exp specials");

	ASSERT(lm_log(1.0) == 0.0, "log 1");
	ASSERT(mnear(lm_log(2.0), 0.6931471805599453), "log 2");
	ASSERT(mnear(lm_log(10.0), 2.302585092994046), "log 10");
	ASSERT(mnear(lm_log(1.0e-10), -23.025850929940457), "log small");
	ASSERT(mnear(lm_log(5.0e-324), -744.4400719213812), "log subnormal");
	ASSERT(lm_isinf(lm_log(0.0)) && lm_log(0.0) < 0.0, "log 0");
	ASSERT(lm_isnan(lm_log(-1.0)), "log negative");

	ASSERT(lm_sin(0.0) == 0.0 && lm_cos(0.0) == 1.0, "sin, cos 0");
	ASSERT(mnear(lm_sin(1.0), 0.8414709848078965), "sin 1");
	ASSERT(mnear(lm_cos(1.0), 0.5403023058681398), "cos 1");
	ASSERT(mnear(lm_sin(-2.5), -0.5984721441039565), "sin -2.5");
	ASSERT(mnear(lm_sin(100.0), -0.5063656411097588), "sin 100");
	ASSERT(mnear(lm_cos(100.0), 0.8623188722876839), "cos 100");
	ASSERT(mnear(lm_sin(1.0e5), 0.03574879797201651), "sin 1e5");
	ASSERT(mnear(lm_cos(1.0e5), -0.9993608074382124), "cos 1e5");
	ASSERT(lm_isnan(lm_sin(LM_INFINITY)) && lm_isnan(lm_cos(0x1p40)),
	       "trig range");

	ASSERT(mnear(lm_pow(2.0, 10.0), 1024.0), "pow 2^10");
	ASSERT(mnear(lm_pow(10000.0, -0.25), 0.1), "pow rope frequency");
	ASSERT(mnear(lm_pow(1.5, 7.25), 18.908698112379714), "pow 1.5^7.25");
	ASSERT(lm_pow(0.0, 0.0) == 1.0 && lm_pow(0.0, 2.0) == 0.0
	       && lm_isinf(lm_pow(0.0, -1.0)), "pow zero base");
	ASSERT(lm_isnan(lm_pow(-2.0, 2.0)), "pow negative base");

	ASSERT(lm_scalbn(1.0, 10) == 1024.0 && lm_scalbn(3.0, -1) == 1.5,
	       "scalbn");
	ASSERT(lm_scalbn(1.0, -1074) == 5.0e-324, "scalbn smallest");
	ASSERT(lm_isinf(lm_scalbn(1.0, 2000)) && lm_scalbn(1.0, -2000) == 0.0,
	       "scalbn saturates");
	ASSERT(lm_fabs(-3.5) == 3.5 && lm_fabs(3.5) == 3.5, "fabs");

	printf("llama: sqrt, exp, log, sin, cos, pow agree with libm\n");
}

/* A two-row weight of one block per row; row 1 is the one decoded. */
static void check_block(uint32_t dtype, const uint8_t *block,
			const double *want, const char *what)
{
	uint8_t data[2 * 40];
	struct lt_weight wt;
	double row[LT_QK], x[LT_QK], y[2], dot = 0.0;
	uint32_t bb = lt_block_bytes(dtype);
	uint32_t i;

	for (i = 0; i < bb; i++) {
		data[i] = 0;
		data[bb + i] = block[i];
	}
	wt.data = data;
	wt.dtype = dtype;
	wt.rows = 2;
	wt.cols = LT_QK;

	ASSERT(lt_dequant_row(&wt, 1, row) == 0, what);
	for (i = 0; i < LT_QK; i++) {
		if (row[i] != want[i])
			printf("llama: %s[%u] = %ld, want %ld micro\n", what, i,
			       ll_test_micro(row[i]), ll_test_micro(want[i]));
		ASSERT(row[i] == want[i], what);
		x[i] = (double) (i + 1);
		dot += want[i] * x[i];
	}
	ASSERT(lt_matvec(&wt, y, x) == 0 && y[1] == dot, what);
	ASSERT(lt_dequant_row(&wt, 2, row) == -1, "row out of range");
}

/* Leg 2: weight formats and tensor operations. */
static void test_tensor_leg(void)
{
	uint8_t blk[40];
	double want[LT_QK], x[8], y[8], w[4], att[8];
	struct lt_weight wt;
	uint8_t f32w[2 * 3 * 4], f16w[2 * 2 * 2];
	const uint32_t qh = 0xa5c3960fu;
	uint32_t j, bit;

	/* IEEE conversions. */
	ASSERT(lt_f16_to_real(0x3c00) == 1.0 && lt_f16_to_real(0xc000) == -2.0,
	       "f16 normals");
	ASSERT(lt_f16_to_real(0x7bff) == 65504.0, "f16 largest");
	ASSERT(lt_f16_to_real(0x0001) == 0x1p-24
	       && lt_f16_to_real(0x03ff) == 1023 * 0x1p-24
	       && lt_f16_to_real(0x0400) == 0x1p-14, "f16 subnormals");
	ASSERT(lt_f16_to_real(0x0000) == 0.0 && lt_f16_to_real(0x8000) == 0.0,
	       "f16 zeros");
	ASSERT(lm_isinf(lt_f16_to_real(0x7c00))
	       && lt_f16_to_real(0xfc00) < 0.0
	       && lm_isnan(lt_f16_to_real(0x7e00)), "f16 specials");
	ASSERT(lt_bf16_to_real(0x3f80) == 1.0 && lt_bf16_to_real(0xc000) == -2.0
	       && lt_bf16_to_real(0x4049) == 3.140625, "bf16");
	ASSERT(lt_f32_to_real(0x40490fdb) == 3.1415927410125732, "f32");

	/* Layout of each type. */
	ASSERT(lt_block_bytes(LT_Q4_0) == 18 && lt_block_bytes(LT_Q4_1) == 20
	       && lt_block_bytes(LT_Q5_0) == 22 && lt_block_bytes(LT_Q5_1) == 24
	       && lt_block_bytes(LT_Q8_0) == 34, "block sizes");
	ASSERT(lt_elem_bytes(LT_F32) == 4 && lt_elem_bytes(LT_F16) == 2
	       && lt_elem_bytes(LT_BF16) == 2 && lt_elem_bytes(LT_Q4_0) == 0,
	       "element sizes");
	ASSERT(lt_data_bytes(LT_F32, 10) == 40 && lt_data_bytes(LT_Q4_0, 64) == 36
	       && lt_data_bytes(LT_Q8_0, 33) == 0, "data sizes");
	ASSERT(!lt_type_supported(9) && !lt_type_supported(12)
	       && lt_type_supported(LT_BF16), "supported types");

	/*
	 * Block types.  The sixteen nibble bytes hold j in the low half
	 * and 15 - j in the high half, so elements 0..15 must count up
	 * and elements 16..31 count down: ggml's order, not the
	 * interleaved order of the Limbo source.
	 */
	for (j = 0; j < 16; j++)
		blk[2 + j] = (uint8_t) (j | ((15 - j) << 4));
	blk[0] = 0x00;
	blk[1] = 0x38;				/* scale 0.5 */
	for (j = 0; j < 16; j++) {
		want[j] = 0.5 * ((double) j - 8.0);
		want[16 + j] = 0.5 * (7.0 - (double) j);
	}
	check_block(LT_Q4_0, blk, want, "q4_0");

	blk[0] = 0x00;
	blk[1] = 0x34;				/* scale 0.25 */
	blk[2] = 0x00;
	blk[3] = 0xbc;				/* minimum -1 */
	for (j = 0; j < 16; j++) {
		blk[4 + j] = (uint8_t) (j | ((15 - j) << 4));
		want[j] = 0.25 * (double) j - 1.0;
		want[16 + j] = 0.25 * (double) (15 - j) - 1.0;
	}
	check_block(LT_Q4_1, blk, want, "q4_1");

	/* Five-bit types: bit i of qh is the top bit of element i. */
	blk[0] = 0x00;
	blk[1] = 0x30;				/* scale 0.125 */
	blk[2] = (uint8_t) qh;
	blk[3] = (uint8_t) (qh >> 8);
	blk[4] = (uint8_t) (qh >> 16);
	blk[5] = (uint8_t) (qh >> 24);
	for (j = 0; j < 16; j++) {
		blk[6 + j] = (uint8_t) (j | ((15 - j) << 4));
		bit = (qh >> j) & 1;
		want[j] = 0.125 * ((double) (j | (bit << 4)) - 16.0);
		bit = (qh >> (16 + j)) & 1;
		want[16 + j] = 0.125 * ((double) ((15 - j) | (bit << 4)) - 16.0);
	}
	check_block(LT_Q5_0, blk, want, "q5_0");

	blk[0] = 0x00;
	blk[1] = 0x30;				/* scale 0.125 */
	blk[2] = 0x00;
	blk[3] = 0x38;				/* minimum 0.5 */
	blk[4] = (uint8_t) qh;
	blk[5] = (uint8_t) (qh >> 8);
	blk[6] = (uint8_t) (qh >> 16);
	blk[7] = (uint8_t) (qh >> 24);
	for (j = 0; j < 16; j++) {
		blk[8 + j] = (uint8_t) (j | ((15 - j) << 4));
		bit = (qh >> j) & 1;
		want[j] = 0.125 * (double) (j | (bit << 4)) + 0.5;
		bit = (qh >> (16 + j)) & 1;
		want[16 + j] = 0.125 * (double) ((15 - j) | (bit << 4)) + 0.5;
	}
	check_block(LT_Q5_1, blk, want, "q5_1");

	blk[0] = 0x00;
	blk[1] = 0x38;				/* scale 0.5 */
	for (j = 0; j < 32; j++) {
		blk[2 + j] = (uint8_t) (int8_t) ((int) j * 8 - 128);
		want[j] = 0.5 * ((double) j * 8.0 - 128.0);
	}
	check_block(LT_Q8_0, blk, want, "q8_0");

	/* Unquantised types: [[1, -2, 0.5], [0.25, 4, -8]] @ [1, 2, 4]. */
	fx_put32(f32w + 0, ggufw_f32_bits(1.0f));
	fx_put32(f32w + 4, ggufw_f32_bits(-2.0f));
	fx_put32(f32w + 8, ggufw_f32_bits(0.5f));
	fx_put32(f32w + 12, ggufw_f32_bits(0.25f));
	fx_put32(f32w + 16, ggufw_f32_bits(4.0f));
	fx_put32(f32w + 20, ggufw_f32_bits(-8.0f));
	wt.data = f32w;
	wt.dtype = LT_F32;
	wt.rows = 2;
	wt.cols = 3;
	x[0] = 1.0;
	x[1] = 2.0;
	x[2] = 4.0;
	ASSERT(lt_matvec(&wt, y, x) == 0 && y[0] == -1.0 && y[1] == -23.75,
	       "f32 matvec");
	ASSERT(lt_dequant_row(&wt, 1, y) == 0 && y[0] == 0.25 && y[1] == 4.0
	       && y[2] == -8.0, "f32 row");

	/* [[1, -2], [0.5, 0.25]] in binary16, then in bfloat16. */
	fx_put16(f16w + 0, 0x3c00);
	fx_put16(f16w + 2, 0xc000);
	fx_put16(f16w + 4, 0x3800);
	fx_put16(f16w + 6, 0x3400);
	wt.data = f16w;
	wt.dtype = LT_F16;
	wt.cols = 2;
	ASSERT(lt_matvec(&wt, y, x) == 0 && y[0] == -3.0 && y[1] == 1.0,
	       "f16 matvec");
	fx_put16(f16w + 0, 0x3f80);
	fx_put16(f16w + 2, 0xc000);
	fx_put16(f16w + 4, 0x3f00);
	fx_put16(f16w + 6, 0x3e80);
	wt.dtype = LT_BF16;
	ASSERT(lt_matvec(&wt, y, x) == 0 && y[0] == -3.0 && y[1] == 1.0,
	       "bf16 matvec");
	ASSERT(lt_dequant_row(&wt, 1, y) == 0 && y[0] == 0.5 && y[1] == 0.25,
	       "bf16 row");

	/* Refusals. */
	wt.dtype = 9;				/* Q8_1 */
	ASSERT(lt_matvec(&wt, y, x) == -1 && lt_dequant_row(&wt, 0, y) == -1,
	       "unsupported type refused");
	wt.dtype = LT_Q4_0;
	wt.cols = 33;
	ASSERT(lt_matvec(&wt, y, x) == -1 && lt_dequant_row(&wt, 0, y) == -1,
	       "partial block refused");

	/* Vector operations. */
	x[0] = 3.0;
	x[1] = 4.0;
	w[0] = 1.0;
	w[1] = 2.0;
	lt_rmsnorm(y, x, w, 2, 0.0);
	ASSERT(near(y[0], 0.848528137423857) && near(y[1], 2.262741699796952),
	       "rmsnorm");
	lt_rmsnorm(x, x, w, 2, 0.0);
	ASSERT(x[0] == y[0] && x[1] == y[1], "rmsnorm in place");
	/* Epsilon is added to the mean square: 12.5 + 12.5 = 5^2. */
	x[0] = 3.0;
	x[1] = 4.0;
	lt_rmsnorm(y, x, w, 2, 12.5);
	ASSERT(near(y[0], 0.6) && near(y[1], 1.6), "rmsnorm epsilon");

	x[0] = 0.0;
	x[1] = lm_log(2.0);
	x[2] = lm_log(3.0);
	x[3] = -LM_INFINITY;
	lt_softmax(x, 4);
	ASSERT(near(x[0], 1.0 / 6.0) && near(x[1], 2.0 / 6.0)
	       && near(x[2], 3.0 / 6.0) && x[3] == 0.0, "softmax");
	x[0] = 1000.0;
	x[1] = 1000.0;
	lt_softmax(x, 2);
	ASSERT(x[0] == 0.5 && x[1] == 0.5, "softmax does not overflow");

	x[0] = 0.0;
	x[1] = 1.0;
	x[2] = -1.0;
	lt_silu(x, 3);
	ASSERT(x[0] == 0.0 && near(x[1], 0.7310585786300049)
	       && near(x[2], -0.2689414213699951), "silu");

	x[0] = 1.0;
	x[1] = 2.0;
	y[0] = 10.0;
	y[1] = 20.0;
	lt_accum(x, y, 2);
	ASSERT(x[0] == 11.0 && x[1] == 22.0, "accum");
	lt_elmul(x, y, 2);
	ASSERT(x[0] == 110.0 && x[1] == 440.0, "elmul");
	lt_scale(x, 0.5, 2);
	ASSERT(x[0] == 55.0 && x[1] == 220.0, "scale");
	lt_copy(y, x, 2);
	ASSERT(y[0] == 55.0 && y[1] == 220.0, "copy");
	w[0] = 1.0;
	w[1] = 2.0;
	w[2] = 3.0;
	w[3] = 4.0;
	lt_matmul(y, w, x, 2, 2);
	ASSERT(y[0] == 495.0 && y[1] == 1045.0, "matmul");

	/*
	 * RoPE, head_dim 4: pair 0 turns by pos radians, pair 1 by
	 * pos * 10000^(-1/2) = pos / 100.
	 */
	for (j = 0; j < 8; j++)
		x[j] = (double) (j + 1);
	lt_rope(x, NULL, 0, 2, 0, 4, 10000.0, 1.0);
	for (j = 0; j < 8; j++)
		ASSERT(x[j] == (double) (j + 1), "rope at position 0");

	x[0] = 1.0;
	x[1] = 0.0;
	x[2] = 0.0;
	x[3] = 1.0;
	x[4] = 0.0;
	x[5] = 2.0;
	x[6] = 1.0;
	x[7] = 0.0;
	y[0] = 1.0;
	y[1] = 0.0;
	y[2] = 1.0;
	y[3] = 0.0;
	lt_rope(x, y, 3, 2, 1, 4, 10000.0, 1.0);
	ASSERT(near(x[0], -0.9899924966004454) && near(x[1], 0.1411200080598672),
	       "rope pair 0");
	ASSERT(near(x[2], -lm_sin(0.03)) && near(x[3], lm_cos(0.03)),
	       "rope pair 1");
	ASSERT(near(x[4], -2.0 * 0.1411200080598672)
	       && near(x[5], 2.0 * -0.9899924966004454), "rope second head");
	ASSERT(near(x[6], lm_cos(0.03)) && near(x[7], lm_sin(0.03)),
	       "rope second head pair 1");
	ASSERT(near(y[0], x[0]) && near(y[1], x[1]) && near(y[2], x[6])
	       && near(y[3], x[7]), "rope keys turn with queries");
	ASSERT(near(x[0] * x[0] + x[1] * x[1], 1.0), "rope preserves length");

	/* A frequency scale of 2 halves the angle. */
	x[0] = 1.0;
	x[1] = 0.0;
	lt_rope(x, NULL, 3, 1, 0, 2, 10000.0, 2.0);
	ASSERT(near(x[0], 0.0707372016677029) && near(x[1], 0.9974949866040544),
	       "rope frequency scale");

	/*
	 * Attention, one head of width 2 over two positions.  Scores are
	 * q.k / sqrt(2) = [0, ln 3], so the weights are [1/4, 3/4].
	 */
	{
		double q[2] = { 1.0, 0.0 };
		double kc[4] = { 0.0, 0.0, 0.0, 0.0 };
		double vc[4] = { 4.0, 0.0, 0.0, 8.0 };

		kc[2] = lm_sqrt(2.0) * lm_log(3.0);
		lt_mha(y, q, kc, vc, att, 1, 1, 2, 1, 2);
		ASSERT(near(att[0], 0.25) && near(att[1], 0.75),
		       "attention weights");
		ASSERT(near(y[0], 1.0) && near(y[1], 6.0), "attention output");

		/* At position 0 the output is the value itself. */
		lt_mha(y, q, kc, vc, att, 1, 1, 2, 0, 2);
		ASSERT(y[0] == 4.0 && y[1] == 0.0, "attention at position 0");
	}

	/*
	 * Grouped queries: four heads of width 1 over two key/value
	 * heads.  With zero queries attention is uniform, so heads 0, 1
	 * average the first value column and heads 2, 3 the second.
	 */
	{
		double q[4] = { 0.0, 0.0, 0.0, 0.0 };
		double kc[4] = { 1.0, 2.0, 3.0, 4.0 };
		double vc[4] = { 10.0, 100.0, 30.0, 300.0 };

		lt_mha(y, q, kc, vc, att, 4, 2, 1, 1, 2);
		ASSERT(y[0] == 20.0 && y[1] == 20.0 && y[2] == 200.0
		       && y[3] == 200.0, "grouped-query attention");
	}

	printf("llama: F32, F16, BF16, Q4_0, Q4_1, Q5_0, Q5_1, Q8_0 decode "
	       "exactly; rmsnorm, softmax, silu, rope, attention correct\n");
}

#define GGUF_BUF	2048

static uint8_t gbuf[GGUF_BUF];
static uint8_t gbuf2[GGUF_BUF];

/* A file with every value type, two arrays and two tensors. */
static size_t build_gguf(uint8_t *buf, uint32_t version, uint32_t alignment)
{
	struct ggufw w;
	uint64_t ne[2], off0, off1;
	uint8_t *p;
	uint32_t i;

	ggufw_begin(&w, buf, GGUF_BUF, version, alignment);

	ggufw_key(&w, "t.u8", GGUF_UINT8);
	ggufw_u8(&w, 200);
	ggufw_key(&w, "t.i8", GGUF_INT8);
	ggufw_u8(&w, 0x9c);			/* -100 */
	ggufw_key(&w, "t.u16", GGUF_UINT16);
	ggufw_u16(&w, 60000);
	ggufw_key(&w, "t.i16", GGUF_INT16);
	ggufw_u16(&w, 0x8ad0);			/* -30000 */
	ggufw_kv_u32(&w, "t.u32", 4000000000u);
	ggufw_key(&w, "t.i32", GGUF_INT32);
	ggufw_u32(&w, 0xffffffffu);		/* -1 */
	ggufw_kv_f32(&w, "t.f32", 1.5f);
	ggufw_key(&w, "t.bool", GGUF_BOOL);
	ggufw_u8(&w, 1);
	ggufw_kv_str(&w, "t.str", "hello");
	ggufw_key(&w, "t.u64", GGUF_UINT64);
	ggufw_u64(&w, 0x100000002ULL);
	ggufw_key(&w, "t.i64", GGUF_INT64);
	ggufw_u64(&w, 0xfffffffffffffffeULL);	/* -2 */
	ggufw_key(&w, "t.f64", GGUF_FLOAT64);
	ggufw_f64(&w, -2.25);

	ggufw_kv_array(&w, "t.ai16", GGUF_INT16, 3);
	ggufw_u16(&w, 1);
	ggufw_u16(&w, 0xffff);			/* -1 */
	ggufw_u16(&w, 300);
	ggufw_kv_array(&w, "t.af32", GGUF_FLOAT32, 2);
	ggufw_f32(&w, 0.5f);
	ggufw_f32(&w, -4.0f);
	ggufw_kv_array(&w, "t.astr", GGUF_STRING, 3);
	ggufw_zstr(&w, "one");
	ggufw_zstr(&w, "");
	ggufw_zstr(&w, "three");
	ggufw_kv_array(&w, "t.empty", GGUF_UINT8, 0);

	ne[0] = 3;
	ne[1] = 2;
	off0 = ggufw_tensor(&w, "first", 2, ne, LT_F32, 24);
	ne[0] = 32;
	off1 = ggufw_tensor(&w, "second", 1, ne, LT_Q8_0, 34);
	ggufw_end_header(&w);

	p = ggufw_data(&w, off0, 24);
	for (i = 0; p != NULL && i < 6; i++)
		fx_put32(p + i * 4, ggufw_f32_bits((float) i + 1.0f));
	p = ggufw_data(&w, off1, 34);
	for (i = 0; p != NULL && i < 34; i++)
		p[i] = (uint8_t) i;

	return w.overflow ? 0 : w.len;
}

#define N_KV		16
#define N_TENSORS	2

static int open_gguf(struct gguf_model *m, const uint8_t *buf, size_t n)
{
	static struct gguf_kv kvs[N_KV + 1];
	static struct gguf_tensor tensors[N_TENSORS];

	return gguf_open(m, buf, n, kvs, N_KV + 1, tensors, N_TENSORS);
}

/* Offset of the first occurrence of z in buf, or n when absent. */
static size_t find_bytes(const uint8_t *buf, size_t n, const char *z)
{
	uint32_t len = 0;
	size_t i;

	while (z[len] != '\0')
		len++;
	for (i = 0; i + len <= n; i++)
		if (bytes_eq((const char *) buf + i, z, len))
			return i;
	return n;
}

/* Leg 3: GGUF parsing. */
static void test_gguf_leg(void)
{
	static struct gguf_kv small_kvs[4];
	static struct gguf_tensor small_tensors[1];
	static struct gguf_tensor tensors[N_TENSORS];
	static struct gguf_kv kvs[N_KV];
	struct gguf_model m;
	const struct gguf_kv *kv;
	const struct gguf_tensor *t;
	const uint8_t *data;
	struct gguf_str_iter it;
	struct gguf_str s;
	uint32_t n_kv, n_tensors;
	size_t n, n64, i, off;
	int64_t iv;
	double fv;

	n = build_gguf(gbuf, 3, 32);
	ASSERT(n != 0, "test file built");

	ASSERT(gguf_peek_counts(gbuf, n, &n_kv, &n_tensors) == GGUF_OK
	       && n_kv == N_KV && n_tensors == N_TENSORS, "peek counts");
	ASSERT(open_gguf(&m, gbuf, n) == GGUF_OK, "open");
	ASSERT(m.version == 3 && m.n_kv == N_KV && m.n_tensors == N_TENSORS
	       && m.alignment == 32 && (m.data_offset & 31) == 0, "header");

	/* Scalars of every type. */
	ASSERT(gguf_get_int(&m, "t.u8", 0) == 200, "u8");
	ASSERT(gguf_get_int(&m, "t.i8", 0) == -100, "i8");
	ASSERT(gguf_get_int(&m, "t.u16", 0) == 60000, "u16");
	ASSERT(gguf_get_int(&m, "t.i16", 0) == -30000, "i16");
	ASSERT(gguf_get_int(&m, "t.u32", 0) == 4000000000LL, "u32");
	ASSERT(gguf_get_int(&m, "t.i32", 0) == -1, "i32");
	ASSERT(gguf_get_int(&m, "t.bool", 0) == 1, "bool");
	ASSERT(gguf_get_int(&m, "t.u64", 0) == 0x100000002LL, "u64");
	ASSERT(gguf_get_int(&m, "t.i64", 0) == -2, "i64");
	ASSERT(gguf_get_float(&m, "t.f32", 0.0) == 1.5, "f32");
	ASSERT(gguf_get_float(&m, "t.f64", 0.0) == -2.25, "f64");
	s = gguf_get_str(&m, "t.str");
	ASSERT(s.n == 5 && bytes_eq(s.p, "hello", 5), "string");
	ASSERT(gguf_str_eq(s, "hello") && !gguf_str_eq(s, "hell")
	       && !gguf_str_eq(s, "hello!"), "string compare");

	/* Defaults for absent keys and for keys of another type. */
	ASSERT(gguf_get_int(&m, "t.none", 7) == 7
	       && gguf_get_int(&m, "t.f32", 7) == 7
	       && gguf_get_int(&m, "t.str", 7) == 7, "integer default");
	ASSERT(gguf_get_float(&m, "t.none", 2.5) == 2.5
	       && gguf_get_float(&m, "t.u8", 2.5) == 2.5, "float default");
	ASSERT(gguf_get_str(&m, "t.u8").n == 0 && gguf_get_str(&m, "t.none").p
	       == NULL, "string default");
	ASSERT(gguf_find_kv(&m, "t.u") == NULL && gguf_find_kv(&m, "t.u8x")
	       == NULL, "keys match whole");

	/* Arrays. */
	kv = gguf_find_kv(&m, "t.ai16");
	ASSERT(kv != NULL && kv->vtype == GGUF_ARRAY && kv->atype == GGUF_INT16
	       && kv->acount == 3, "int array");
	ASSERT(gguf_arr_int(kv, 0, &iv) == 0 && iv == 1, "int element 0");
	ASSERT(gguf_arr_int(kv, 1, &iv) == 0 && iv == -1, "int element 1");
	ASSERT(gguf_arr_int(kv, 2, &iv) == 0 && iv == 300, "int element 2");
	ASSERT(gguf_arr_int(kv, 3, &iv) == -1, "int element out of range");
	ASSERT(gguf_arr_float(kv, 0, &fv) == -1, "int array is not float");

	kv = gguf_find_kv(&m, "t.af32");
	ASSERT(gguf_arr_float(kv, 0, &fv) == 0 && fv == 0.5, "float element 0");
	ASSERT(gguf_arr_float(kv, 1, &fv) == 0 && fv == -4.0, "float element 1");
	ASSERT(gguf_arr_float(kv, 2, &fv) == -1 && gguf_arr_int(kv, 0, &iv) == -1,
	       "float array bounds and type");

	kv = gguf_find_kv(&m, "t.astr");
	ASSERT(gguf_str_iter_init(kv, &it) == 0, "string array");
	ASSERT(gguf_str_iter_next(&it, &s) && gguf_str_eq(s, "one"), "string 0");
	ASSERT(gguf_str_iter_next(&it, &s) && s.n == 0, "string 1 empty");
	ASSERT(gguf_str_iter_next(&it, &s) && gguf_str_eq(s, "three"), "string 2");
	ASSERT(!gguf_str_iter_next(&it, &s), "string array end");
	ASSERT(gguf_str_iter_init(gguf_find_kv(&m, "t.ai16"), &it) == -1
	       && !gguf_str_iter_next(&it, &s), "int array is not strings");
	kv = gguf_find_kv(&m, "t.empty");
	ASSERT(kv != NULL && kv->acount == 0 && gguf_arr_int(kv, 0, &iv) == -1,
	       "empty array");

	/* Tensors. */
	t = gguf_find_tensor(&m, "first");
	ASSERT(t != NULL && t->ndim == 2 && t->ne[0] == 3 && t->ne[1] == 2
	       && t->dtype == LT_F32 && t->offset == 0 && t->nbytes == 24,
	       "first tensor");
	data = gguf_tensor_data(&m, t);
	ASSERT(data == gbuf + m.data_offset
	       && lt_f32_to_real(lt_getle32(data + 20)) == 6.0, "first data");
	t = gguf_find_tensor(&m, "second");
	ASSERT(t != NULL && t->ndim == 1 && t->ne[0] == 32 && t->dtype == LT_Q8_0
	       && t->offset == 32 && t->nbytes == 34, "second tensor");
	data = gguf_tensor_data(&m, t);
	ASSERT(data == gbuf + m.data_offset + 32 && data[33] == 33
	       && data + 34 == gbuf + n, "second data");
	ASSERT(gguf_find_tensor(&m, "third") == NULL, "absent tensor");

	/* The caller's arrays bound what is parsed. */
	ASSERT(gguf_open(&m, gbuf, n, small_kvs, 4, tensors, N_TENSORS)
	       == GGUF_E_CAPACITY, "kv capacity");
	ASSERT(gguf_open(&m, gbuf, n, kvs, N_KV, small_tensors, 1)
	       == GGUF_E_CAPACITY, "tensor capacity");
	ASSERT(gguf_open(&m, gbuf, n, kvs, N_KV, tensors, N_TENSORS) == GGUF_OK,
	       "exact capacity");

	/* Every proper prefix fails cleanly until the header is whole;
	   after that the missing tensor data is what is refused. */
	for (i = 0; i < n; i++) {
		if (open_gguf(&m, gbuf, i) != GGUF_OK) {
			ASSERT(i < n - 34 - 8 - 24, "header complete");
			continue;
		}
		ASSERT(gguf_tensor_data(&m, gguf_find_tensor(&m, "second"))
		       == NULL, "truncated tensor refused");
	}

	/* Versions: 2 and 3 only. */
	ASSERT(build_gguf(gbuf2, 2, 32) == n && open_gguf(&m, gbuf2, n)
	       == GGUF_OK && m.version == 2, "version 2");
	gbuf2[4] = 1;
	ASSERT(open_gguf(&m, gbuf2, n) == GGUF_E_VERSION, "version 1");
	gbuf2[4] = 4;
	ASSERT(open_gguf(&m, gbuf2, n) == GGUF_E_VERSION, "version 4");
	gbuf2[4] = 3;
	gbuf2[3] = 'f';
	ASSERT(open_gguf(&m, gbuf2, n) == GGUF_E_MAGIC, "magic");
	ASSERT(open_gguf(&m, gbuf2, 3) == GGUF_E_SHORT, "shorter than magic");

	/* Alignment: honoured when a power of two, refused otherwise. */
	n64 = build_gguf(gbuf2, 3, 64);
	ASSERT(n64 != 0 && open_gguf(&m, gbuf2, n64) == GGUF_OK
	       && m.alignment == 64 && (m.data_offset & 63) == 0
	       && m.n_kv == N_KV + 1, "alignment 64");
	t = gguf_find_tensor(&m, "second");
	ASSERT(t->offset == 64 && gguf_tensor_data(&m, t)[1] == 1,
	       "aligned tensor offset");
	off = find_bytes(gbuf2, n64, "general.alignment") + 17 + 4;
	gbuf2[off] = 24;
	ASSERT(open_gguf(&m, gbuf2, n64) == GGUF_E_FORMAT, "alignment 24");
	gbuf2[off] = 0;
	ASSERT(open_gguf(&m, gbuf2, n64) == GGUF_E_FORMAT, "alignment 0");
	gbuf2[off] = 64;
	gbuf2[off - 4] = GGUF_INT32;
	ASSERT(open_gguf(&m, gbuf2, n64) == GGUF_E_FORMAT, "alignment type");

	/* Impossible fields. */
	ASSERT(build_gguf(gbuf2, 3, 32) == n, "rebuild");
	off = find_bytes(gbuf2, n, "t.bool") + 6;
	gbuf2[off] = 13;
	ASSERT(open_gguf(&m, gbuf2, n) == GGUF_E_FORMAT, "unknown value type");
	gbuf2[off] = GGUF_BOOL;

	off = find_bytes(gbuf2, n, "t.ai16") + 6 + 4;
	gbuf2[off] = GGUF_ARRAY;
	ASSERT(open_gguf(&m, gbuf2, n) == GGUF_E_FORMAT, "nested array");
	gbuf2[off] = GGUF_INT16;
	gbuf2[off + 4 + 7] = 0x40;		/* count 2^62 */
	ASSERT(open_gguf(&m, gbuf2, n) == GGUF_E_SHORT, "array count too large");
	gbuf2[off + 4 + 7] = 0;

	off = find_bytes(gbuf2, n, "t.astr") + 6 + 4 + 4;
	gbuf2[off + 7] = 0x40;
	ASSERT(open_gguf(&m, gbuf2, n) == GGUF_E_SHORT,
	       "string array count too large");
	gbuf2[off + 7] = 0;
	gbuf2[off + 8 + 4] = 1;			/* first string 2^32 + 3 long */
	ASSERT(open_gguf(&m, gbuf2, n) == GGUF_E_FORMAT, "string too long");
	gbuf2[off + 8 + 4] = 0;
	gbuf2[off + 8 + 2] = 1;			/* first string 65539 long */
	ASSERT(open_gguf(&m, gbuf2, n) == GGUF_E_SHORT, "string past the end");
	gbuf2[off + 8 + 2] = 0;

	gbuf2[8 + 7] = 0x10;			/* tensor count 2^60 */
	ASSERT(open_gguf(&m, gbuf2, n) == GGUF_E_SHORT
	       && gguf_peek_counts(gbuf2, n, &n_kv, &n_tensors) == GGUF_E_SHORT,
	       "tensor count too large");
	gbuf2[8 + 7] = 0;
	gbuf2[16 + 7] = 0x10;			/* key/value count 2^60 */
	ASSERT(open_gguf(&m, gbuf2, n) == GGUF_E_SHORT, "kv count too large");
	gbuf2[16 + 7] = 0;

	off = find_bytes(gbuf2, n, "first") + 5;
	gbuf2[off] = 5;
	ASSERT(open_gguf(&m, gbuf2, n) == GGUF_E_FORMAT, "too many dimensions");
	gbuf2[off] = 2;
	gbuf2[off + 4 + 7] = 0x80;		/* 2^63 x 2 elements */
	ASSERT(open_gguf(&m, gbuf2, n) == GGUF_E_FORMAT, "element count overflow");
	gbuf2[off + 4 + 7] = 0;

	/* A tensor the image does not hold, and one of an unknown type,
	   parse but yield no data. */
	gbuf2[off + 4 + 16 + 4 + 2] = 1;	/* offset 65536 */
	ASSERT(open_gguf(&m, gbuf2, n) == GGUF_OK
	       && gguf_tensor_data(&m, gguf_find_tensor(&m, "first")) == NULL
	       && gguf_tensor_data(&m, gguf_find_tensor(&m, "second")) != NULL,
	       "tensor outside the image");
	gbuf2[off + 4 + 16 + 4 + 2] = 0;
	gbuf2[off + 4 + 16] = 12;		/* Q4_K */
	ASSERT(open_gguf(&m, gbuf2, n) == GGUF_OK, "unknown tensor type parses");
	t = gguf_find_tensor(&m, "first");
	ASSERT(t->dtype == 12 && t->nbytes == 0 && gguf_tensor_data(&m, t)
	       == NULL, "unknown tensor type has no data");

	printf("llama: GGUF v2/v3 parsed, %u truncations and 15 malformed "
	       "fields refused\n", (unsigned) n);
}

#define SP	"\xe2\x96\x81"
#define EACUTE	"\xc3\xa9"

static const struct ltk_tok tk_tokens[] = {
	{ "<unk>", 5 },		/* 0 */
	{ "<s>", 3 },		/* 1 */
	{ "</s>", 4 },		/* 2 */
	{ "<0x41>", 6 },	/* 3: A */
	{ "<0xc3>", 6 },	/* 4: lower-case hex decodes, never encodes */
	{ "<0xE6>", 6 },	/* 5 */
	{ "a", 1 },		/* 6 */
	{ "b", 1 },		/* 7 */
	{ "c", 1 },		/* 8 */
	{ "ab", 2 },		/* 9 */
	{ "bc", 2 },		/* 10 */
	{ "abc", 3 },		/* 11 */
	{ "aa", 2 },		/* 12 */
	{ SP, 3 },		/* 13 */
	{ SP "a", 4 },		/* 14 */
	{ EACUTE, 2 },		/* 15 */
	{ "a" EACUTE, 3 },	/* 16 */
	{ "<|x|>", 5 },		/* 17: control */
	{ "<|x|>y", 6 },	/* 18: user-defined, longer */
	{ "b", 1 },		/* 19: duplicate of 7 */
	{ "bcb", 3 },		/* 20 */
};

#define TK_N	((uint32_t) (sizeof(tk_tokens) / sizeof(tk_tokens[0])))

static const double tk_scores[] = {
	0.0, 0.0, 0.0, 0.0, 0.0, 0.0,
	-1.0, -1.0, -1.0,
	-1.0,		/* ab */
	-0.5,		/* bc: outranks ab */
	-0.2,		/* abc */
	-0.7,		/* aa */
	-1.0, -0.3, -1.0, -0.4, 0.0, 0.0, -1.0,
	-3.0,		/* bcb */
};

static const int32_t tk_types[] = {
	LTK_UNKNOWN, LTK_CONTROL, LTK_CONTROL, LTK_BYTE, LTK_BYTE, LTK_BYTE,
	LTK_NORMAL, LTK_NORMAL, LTK_NORMAL, LTK_NORMAL, LTK_NORMAL, LTK_NORMAL,
	LTK_NORMAL, LTK_NORMAL, LTK_NORMAL, LTK_NORMAL, LTK_NORMAL,
	LTK_CONTROL, LTK_USERDEF, LTK_NORMAL, LTK_NORMAL,
};

#define TK_TEXT	64

static struct ltk_vocab tk_vocab;
static struct ltk_work tk_work;
static int32_t tk_ids[LTK_MAX_IDS(TK_TEXT)];

/* Encode z and compare with the n ids given. */
static int enc_is(const char *z, int bos, int eos, int special, uint32_t n,
		  const int32_t *want)
{
	uint32_t len = 0, i;
	int32_t cnt;

	while (z[len] != '\0')
		len++;
	cnt = ltk_encode_ex(&tk_vocab, z, len, bos, eos, special, tk_ids,
			    LTK_MAX_IDS(TK_TEXT), &tk_work);
	if (cnt == (int32_t) n) {
		for (i = 0; i < n && tk_ids[i] == want[i]; i++)
			;
		if (i == n)
			return 1;
	}
	printf("llama: encode \"%s\": got %d ids:", z, cnt);
	for (i = 0; cnt > 0 && i < (uint32_t) cnt; i++)
		printf(" %d", tk_ids[i]);
	printf("\n");
	return 0;
}

#define ENC(z, bos, eos, special, ...)					\
	enc_is(z, bos, eos, special,					\
	       (uint32_t) (sizeof((int32_t[]){ __VA_ARGS__ }) / sizeof(int32_t)), \
	       (int32_t[]){ __VA_ARGS__ })

/* Leg 4: tokenizer. */
static void test_tokenizer_leg(void)
{
	static uint32_t index[TK_N];
	static char wtext[LTK_WORK_TEXT(TK_TEXT)];
	static struct ltk_slot wslots[LTK_WORK_SLOTS(TK_TEXT)];
	struct ltk_vocab *v = &tk_vocab;
	char out[32];
	int32_t ids[8];
	int32_t k;

	tk_work.text = wtext;
	tk_work.text_cap = sizeof(wtext);
	tk_work.slots = wslots;
	tk_work.slot_cap = LTK_WORK_SLOTS(TK_TEXT);

	ltk_vocab_init(v, tk_tokens, tk_scores, tk_types, TK_N, 1, 2, index);
	ASSERT(v->size == TK_N && v->bos_id == 1 && v->eos_id == 2
	       && v->pad_id == -1 && v->unk_id == 0, "vocabulary fields");
	ASSERT(!v->escape_spaces && !v->add_space_prefix, "flags start off");

	/* Lookup. */
	ASSERT(ltk_find(v, "abc", 3) == 11 && ltk_find(v, "ab", 2) == 9
	       && ltk_find(v, "a", 1) == 6 && ltk_find(v, SP "a", 4) == 14,
	       "find");
	ASSERT(ltk_find(v, "abcd", 4) == -1 && ltk_find(v, "", 0) == -1
	       && ltk_find(v, "zz", 2) == -1, "find absent");
	ASSERT(ltk_find(v, "b", 1) == 7, "duplicate resolves to lowest id");
	ASSERT(v->byte_id[0x41] == 3 && v->byte_id[0xe6] == 5
	       && v->byte_id[0xc3] == -1 && v->byte_id[0x42] == -1,
	       "byte token map");

	/* Decoding one token. */
	ASSERT(ltk_decode_token(v, 11, out, sizeof(out)) == 3
	       && bytes_eq(out, "abc", 3), "decode plain");
	ASSERT(ltk_decode_token(v, 3, out, sizeof(out)) == 1 && out[0] == 'A',
	       "decode byte token");
	ASSERT(ltk_decode_token(v, 4, out, sizeof(out)) == 1
	       && (unsigned char) out[0] == 0xc3, "decode lower-case hex");
	ASSERT(ltk_decode_token(v, 14, out, sizeof(out)) == 2
	       && bytes_eq(out, " a", 2), "decode space symbol");
	ASSERT(ltk_decode_token(v, 1, out, sizeof(out)) == 3
	       && bytes_eq(out, "<s>", 3), "decode control token");
	ASSERT(ltk_decode_token(v, -1, out, sizeof(out)) == 0
	       && ltk_decode_token(v, TK_N, out, sizeof(out)) == 0,
	       "decode out of range");
	ASSERT(ltk_decode_token(v, 11, out, 2) == -1
	       && ltk_decode_token(v, 3, out, 0) == -1, "decode overflow");

	/* Empty input and the BOS/EOS flags. */
	ASSERT(ltk_encode(v, "", 0, 0, 0, tk_ids, 4, &tk_work) == 0, "empty");
	ASSERT(ENC("", 1, 0, 0, 1), "empty with bos");
	ASSERT(ENC("", 1, 1, 0, 1, 2), "empty with bos and eos");
	ASSERT(ENC("a", 0, 0, 0, 6), "single token");
	ASSERT(ENC("a", 1, 1, 0, 1, 6, 2), "bos and eos around text");

	/* Merges go by score: bc outranks ab, then a+bc makes abc. */
	ASSERT(ENC("abc", 0, 0, 0, 11), "merge to the full token");
	ASSERT(ENC("ab", 0, 0, 0, 9) && ENC("bc", 0, 0, 0, 10), "pair merges");
	ASSERT(ENC("abcb", 0, 0, 0, 11, 7), "best score first");
	ASSERT(ENC("cab", 0, 0, 0, 8, 9), "no merge across c");
	/* bcb exists but ranks below abc and bc, which form first. */
	ASSERT(ENC("bcb", 0, 0, 0, 20) && ENC("abcbcb", 0, 0, 0, 11, 20),
	       "lower-ranked merge still applies");
	ASSERT(ENC("bcbc", 0, 0, 0, 10, 10), "higher-ranked pair to the right");
	/* Equal scores: the leftmost pair merges first. */
	ASSERT(ENC("aaa", 0, 0, 0, 12, 6) && ENC("aaaa", 0, 0, 0, 12, 12),
	       "ties go left");

	/* Code points, not bytes, are the units. */
	ASSERT(ENC(EACUTE, 0, 0, 0, 15), "two-byte character");
	ASSERT(ENC("a" EACUTE "a", 0, 0, 0, 16, 6), "merge with a character");

	/* Bytes with no token of their own fall back to byte tokens, or
	   to the unknown token when there is none. */
	ASSERT(ENC("A", 0, 0, 0, 3), "byte fallback");
	ASSERT(ENC("aBa", 0, 0, 0, 6, 0, 6), "unknown token");
	ASSERT(ENC("\xe6\x97\xa5", 0, 0, 0, 5, 0, 0), "character as bytes");
	/* Malformed UTF-8 is taken a byte at a time. */
	ASSERT(ENC("a\xe6", 0, 0, 0, 6, 5), "truncated sequence");
	ASSERT(ENC("\xa9" "a", 0, 0, 0, 0, 6), "stray continuation byte");
	ASSERT(ENC("\xe6" "ab", 0, 0, 0, 5, 9), "lead byte without continuation");

	/* A plain space has no token here until spaces are escaped. */
	ASSERT(ENC("a a", 0, 0, 0, 6, 0, 6), "space unescaped");
	v->escape_spaces = 1;
	ASSERT(ENC("a a", 0, 0, 0, 6, 14), "space escaped");
	ASSERT(ENC(" ", 0, 0, 0, 13), "lone space");
	v->add_space_prefix = 1;
	ASSERT(ENC("a a", 0, 0, 0, 14, 14), "space prefix");
	ASSERT(ENC("", 1, 0, 0, 1), "no prefix for empty text");

	/* Decoding drops the prefix again, after any control tokens. */
	ids[0] = 1;
	ids[1] = 14;
	ids[2] = 14;
	ASSERT(ltk_decode(v, ids, 3, out, sizeof(out)) == 6
	       && bytes_eq(out, "<s>a a", 7), "decode strips the prefix");
	ASSERT(ltk_decode(v, ids + 1, 2, out, sizeof(out)) == 3
	       && bytes_eq(out, "a a", 4), "round trip");
	ASSERT(ltk_decode(v, ids + 1, 2, out, 3) == -1, "decode needs the NUL");
	v->add_space_prefix = 0;
	ASSERT(ltk_decode(v, ids + 1, 2, out, sizeof(out)) == 4
	       && bytes_eq(out, " a a", 5), "decode without prefix flag");
	ASSERT(ltk_decode(v, ids, 0, out, sizeof(out)) == 0 && out[0] == '\0',
	       "decode nothing");
	v->escape_spaces = 0;

	/* Special tokens: spelled out, they are text unless parsing is
	   asked for; the longest spelling wins. */
	ASSERT(ENC("a<s>b", 0, 0, 1, 6, 1, 7), "control token parsed");
	k = ltk_encode(v, "a<s>b", 5, 0, 0, tk_ids, LTK_MAX_IDS(TK_TEXT),
		       &tk_work);
	ASSERT(k == 5 && tk_ids[0] == 6 && tk_ids[4] == 7 && tk_ids[1] == 0,
	       "control token as text");
	ASSERT(ENC("<|x|>a", 0, 0, 1, 17, 6), "control token at the start");
	ASSERT(ENC("a<|x|>yb", 0, 0, 1, 6, 18, 7), "longest special wins");
	ASSERT(ENC("<s></s>", 1, 1, 1, 1, 1, 2, 2), "adjacent specials");
	v->escape_spaces = 1;
	v->add_space_prefix = 1;
	ASSERT(ENC("a<s>a", 0, 0, 1, 14, 1, 14), "prefix after a special");
	v->escape_spaces = 0;
	v->add_space_prefix = 0;

	/* Without a type array there are no byte or special tokens. */
	ltk_vocab_init(v, tk_tokens, NULL, NULL, TK_N, 1, 2, index);
	ASSERT(ltk_decode_token(v, 3, out, sizeof(out)) == 6
	       && bytes_eq(out, "<0x41>", 6), "byte token without types");
	ASSERT(ENC("<s>", 0, 0, 1, 0, 0, 0), "special parsing without types");
	/* Without scores every merge ranks equal, so the leftmost wins and
	   bc+b forms before the second bc can. */
	ASSERT(ENC("bcbc", 0, 0, 0, 20, 8), "merges without scores");

	printf("llama: tokenizer merges by score, falls back to bytes, "
	       "parses special tokens\n");
}

static uint32_t s_idx[FXE_SAMPLER_N];
static double s_logits[FXE_SAMPLER_N];

static void fill_logits(void)
{
	uint32_t i;

	for (i = 0; i < FXE_SAMPLER_N; i++)
		s_logits[i] = 3.0 * lm_sin(0.7 * (double) i);
}

/* Sixteen draws, each from fresh logits, against the reference's. */
static void check_draws(const struct ls_config *cfg, const int32_t *want,
			struct ls_state *s, const char *what)
{
	int32_t got[FXE_SAMPLER_DRAWS];
	uint32_t i, bad = 0;

	ls_init(s, cfg, s_idx, FXE_SAMPLER_N);
	for (i = 0; i < FXE_SAMPLER_DRAWS; i++) {
		fill_logits();
		got[i] = ls_sample(s, s_logits, FXE_SAMPLER_N);
		bad += got[i] != want[i];
	}
	if (bad) {
		printf("llama: %s draws:", what);
		for (i = 0; i < FXE_SAMPLER_DRAWS; i++)
			printf(" %d", got[i]);
		printf("\n");
	}
	ASSERT(bad == 0, what);
}

/* Leg 5: samplers. */
static void test_sampler_leg(void)
{
	struct ls_config cfg;
	struct ls_state s, s2;
	double x[5], p[4];
	uint32_t hits[4];
	uint32_t i;
	int32_t id;

	ls_default_config(&cfg);
	ASSERT(cfg.temperature == 0.8 && cfg.top_k == 40 && cfg.top_p == 0.95
	       && cfg.min_p == 0.05 && cfg.mirostat == 0
	       && cfg.mirostat_tau == 5.0 && cfg.mirostat_eta == 0.1
	       && cfg.seed == 42, "default configuration");

	ls_init(&s, &cfg, s_idx, FXE_SAMPLER_N);
	ASSERT(s.mu == 10.0 && s.rng == 42, "initial state");
	cfg.seed = 0;
	ls_init(&s, &cfg, s_idx, FXE_SAMPLER_N);
	ASSERT(s.rng == 1, "zero seed replaced");

	/* xorshift32 from seed 1 is the published sequence. */
	for (i = 0; i < 8; i++)
		ASSERT(ls_next_int(&s) == fxe_xorshift[i], "xorshift32");
	s.rng = 1;
	ASSERT(ls_next_real(&s) == 270369.0 / 16777216.0, "uniform real");
	for (i = 0; i < 1000; i++) {
		x[0] = ls_next_real(&s);
		ASSERT(x[0] >= 0.0 && x[0] < 1.0, "uniform range");
	}

	x[0] = 1.0;
	x[1] = 5.0;
	x[2] = 3.0;
	x[3] = 5.0;
	x[4] = 2.0;
	ASSERT(ls_argmax(x, 5) == 1, "argmax takes the first maximum");

	ls_apply_temperature(x, 5, 0.5);
	ASSERT(x[0] == 2.0 && x[1] == 10.0 && x[4] == 4.0, "temperature");
	ls_apply_temperature(x, 5, 1.0);
	ls_apply_temperature(x, 5, 0.0);
	ls_apply_temperature(x, 5, -1.0);
	ASSERT(x[0] == 2.0 && x[1] == 10.0, "temperature no-ops");

	/* Top-k masks to -infinity and keeps ties at the threshold. */
	ASSERT(ls_apply_topk(&s, x, 5, 3) == 0, "top-k");
	ASSERT(x[1] == 10.0 && x[3] == 10.0 && x[2] == 6.0
	       && x[0] == -LM_INFINITY && x[4] == -LM_INFINITY, "top-k mask");
	x[0] = 2.0;
	x[4] = 4.0;
	ASSERT(ls_apply_topk(&s, x, 5, 1) == 0 && x[1] == 10.0 && x[3] == 10.0
	       && x[2] == -LM_INFINITY, "top-k keeps ties");
	x[0] = 2.0;
	x[2] = 6.0;
	ASSERT(ls_apply_topk(&s, x, 5, 0) == 0 && ls_apply_topk(&s, x, 5, 5) == 0
	       && ls_apply_topk(&s, x, 5, 9) == 0 && x[2] == 6.0
	       && x[0] == 2.0, "top-k no-ops");
	s.idx_cap = 4;
	ASSERT(ls_apply_topk(&s, x, 5, 2) == -1, "top-k scratch too small");
	s.idx_cap = FXE_SAMPLER_N;

	/* A masked token can never be drawn. */
	x[0] = 0.0;
	x[1] = 0.0;
	x[2] = -1.0;
	x[3] = 0.0;
	x[4] = -1.0;
	ASSERT(ls_apply_topk(&s, x, 5, 3) == 0, "top-k for draw");
	lt_softmax(x, 5);
	ASSERT(x[2] == 0.0 && x[4] == 0.0 && near(x[0], 1.0 / 3.0),
	       "masked tokens have zero probability");

	p[0] = 0.5;
	p[1] = 0.3;
	p[2] = 0.15;
	p[3] = 0.05;
	ls_apply_minp(p, 4, 0.2);
	ASSERT(p[0] == 0.5 && p[1] == 0.3 && p[2] == 0.15 && p[3] == 0.0,
	       "min-p");
	ls_apply_minp(p, 4, 0.0);
	ASSERT(p[2] == 0.15, "min-p off");
	p[3] = 0.05;

	/* Nucleus of mass 0.7: tokens 0 and 1 only, both drawn. */
	hits[0] = hits[1] = hits[2] = hits[3] = 0;
	for (i = 0; i < 400; i++) {
		id = ls_sample_topp(&s, p, 4, 0.7);
		ASSERT(id == 0 || id == 1, "top-p stays in the nucleus");
		hits[id]++;
	}
	ASSERT(hits[0] > 200 && hits[1] > 100, "top-p draws by weight");
	for (i = 0; i < 50; i++)
		ASSERT(ls_sample_topp(&s, p, 4, 0.01) == 0, "tiny nucleus");
	ASSERT(ls_sample_topp(&s, p, 0, 0.5) == -1, "top-p of nothing");

	/* Categorical draws follow the weights: 1/8, 2/8, 0, 5/8. */
	p[0] = 1.0;
	p[1] = 2.0;
	p[2] = 0.0;
	p[3] = 5.0;
	hits[0] = hits[1] = hits[2] = hits[3] = 0;
	for (i = 0; i < 8000; i++)
		hits[ls_sample_dist(&s, p, 4)]++;
	ASSERT(hits[0] > 850 && hits[0] < 1150, "weight 1 of 8");
	ASSERT(hits[1] > 1800 && hits[1] < 2200, "weight 2 of 8");
	ASSERT(hits[2] == 0, "weight 0");
	ASSERT(hits[3] > 4800 && hits[3] < 5200, "weight 5 of 8");
	p[0] = 0.0;
	p[1] = 0.0;
	p[3] = 0.0;
	ASSERT(ls_sample_dist(&s, p, 4) == 0, "all-zero weights");
	ASSERT(ls_sample_dist(&s, p, 0) == -1, "no weights");

	/* Greedy when the temperature is zero. */
	ls_default_config(&cfg);
	cfg.temperature = 0.0;
	ls_init(&s, &cfg, s_idx, FXE_SAMPLER_N);
	fill_logits();
	ASSERT(ls_sample(&s, s_logits, FXE_SAMPLER_N)
	       == (int32_t) ls_argmax(s_logits, FXE_SAMPLER_N), "greedy");
	ASSERT(s.rng == 42, "greedy draws nothing");
	ASSERT(ls_sample(&s, s_logits, 0) == -1, "empty vocabulary");

	/* Same seed, same tokens; another seed, other tokens. */
	ls_default_config(&cfg);
	ls_init(&s, &cfg, s_idx, FXE_SAMPLER_N);
	ls_init(&s2, &cfg, s_idx, FXE_SAMPLER_N);
	for (i = 0; i < 32; i++) {
		fill_logits();
		id = ls_sample(&s, s_logits, FXE_SAMPLER_N);
		fill_logits();
		ASSERT(ls_sample(&s2, s_logits, FXE_SAMPLER_N) == id,
		       "deterministic");
	}

	/* Each strategy against the reference implementation. */
	ls_default_config(&cfg);
	check_draws(&cfg, fxe_draw_default, &s, "default");
	cfg.top_k = 5;
	cfg.top_p = 1.0;
	cfg.min_p = 0.0;
	cfg.seed = 3;
	check_draws(&cfg, fxe_draw_topk, &s, "top-k");
	cfg.top_k = 0;
	cfg.top_p = 0.5;
	cfg.seed = 4;
	check_draws(&cfg, fxe_draw_topp, &s, "top-p");
	cfg.top_p = 1.0;
	cfg.min_p = 0.3;
	cfg.seed = 5;
	check_draws(&cfg, fxe_draw_minp, &s, "min-p");
	cfg.min_p = 0.0;
	cfg.temperature = 1.0;
	cfg.seed = 6;
	check_draws(&cfg, fxe_draw_plain, &s, "categorical");

	ls_default_config(&cfg);
	cfg.mirostat = 1;
	cfg.mirostat_tau = 3.0;
	cfg.seed = 8;
	check_draws(&cfg, fxe_draw_mirostat1, &s, "mirostat v1");
	ASSERT(near(s.mu, FXE_DRAW_MIROSTAT1_MU), "mirostat v1 mu");
	cfg.mirostat = 2;
	cfg.seed = 9;
	check_draws(&cfg, fxe_draw_mirostat2, &s, "mirostat v2");
	ASSERT(near(s.mu, FXE_DRAW_MIROSTAT2_MU), "mirostat v2 mu");

	/*
	 * Mirostat v2 by hand, on p = [1/2, 1/4, 1/8, 1/8].  With mu
	 * below 1 bit only the first token survives; its surprise is
	 * then 0, so mu rises by eta * tau.
	 */
	cfg.temperature = 1.0;
	cfg.mirostat_tau = 0.25;
	cfg.mirostat_eta = 0.5;
	ls_init(&s, &cfg, s_idx, FXE_SAMPLER_N);
	ASSERT(s.mu == 0.5, "mirostat initial mu");
	x[0] = lm_log(4.0);
	x[1] = lm_log(2.0);
	x[2] = 0.0;
	x[3] = 0.0;
	ASSERT(ls_sample_mirostat_v2(&s, x, 4) == 0, "mirostat truncates to one");
	ASSERT(near(s.mu, 0.625), "mirostat mu update");
	/* With mu = 2.5 bits the 3-bit tokens are cut: 0 and 1 remain. */
	s.mu = 2.5;
	hits[0] = hits[1] = hits[2] = hits[3] = 0;
	for (i = 0; i < 300; i++) {
		x[0] = lm_log(4.0);
		x[1] = lm_log(2.0);
		x[2] = 0.0;
		x[3] = 0.0;
		s.mu = 2.5;
		hits[ls_sample_mirostat_v2(&s, x, 4)]++;
	}
	ASSERT(hits[0] > 150 && hits[1] > 50 && hits[2] == 0 && hits[3] == 0,
	       "mirostat cuts by surprise");

	/* Ranking strategies need scratch for the whole vocabulary. */
	ls_default_config(&cfg);
	ls_init(&s, &cfg, s_idx, FXE_SAMPLER_N - 1);
	fill_logits();
	ASSERT(ls_sample(&s, s_logits, FXE_SAMPLER_N) == -1, "scratch too small");
	cfg.mirostat = 1;
	ls_init(&s, &cfg, s_idx, FXE_SAMPLER_N - 1);
	fill_logits();
	ASSERT(ls_sample(&s, s_logits, FXE_SAMPLER_N) == -1,
	       "mirostat v1 scratch too small");

	printf("llama: xorshift32, top-k, min-p, top-p, categorical and "
	       "mirostat v1/v2 sampling match the reference\n");
}

static void run_all(void)
{
	test_math_leg();
	test_tensor_leg();
	test_gguf_leg();
	test_tokenizer_leg();
	test_sampler_leg();
	printf("llama core test: PASS\n");
}

#ifdef LLAMA_HOST_TEST

int main(void)
{
	run_all();
	return 0;
}

#else

int main(int argc, char *argv[], int envc, char *envp[])
{
	run_all();
	return 0;
}

#endif
