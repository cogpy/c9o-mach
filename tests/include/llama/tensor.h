/*
 * Tensor operations for LLaMA inference in freestanding Mach test
 * modules: quantised matrix-vector products, RMSNorm, softmax, SiLU,
 * rotary position embedding and grouped-query attention.
 *
 * Copyright (C) 2026 llama.limbo authors
 *
 * Ported to C from llama.limbo (lib/tensor.b, module/tensor.m, and the
 * dequant_row routine of lib/llama.b), https://github.com/cogpy/llama.limbo.
 * That project is licensed under the GNU Affero General Public License
 * version 3; this file is a derivative work and is distributed under
 * the same license.  The license text is in LICENSE.AGPL-3.0 beside
 * this file.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as
 * published by the Free Software Foundation, version 3.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * Differences from the Limbo source (see docs/llama-inference.md):
 *   - Q4_0, Q4_1, Q5_0 and Q5_1 use ggml's element order, in which a
 *     block's low nibbles are elements 0..15 and its high nibbles are
 *     elements 16..31.  The Limbo source interleaves them.
 *   - Q8_1 is not supported: no tool stores tensors in it and its
 *     block size is not agreed between ggml and gguf-py.
 *   - An unsupported type is an error, not a silent F32 fallback.
 *   - Block decoding lives in one place (lt_dequant_block) and is
 *     shared by lt_matvec and lt_dequant_row.
 */

#ifndef _LLAMA_TENSOR_H_
#define _LLAMA_TENSOR_H_

#include <stddef.h>
#include <stdint.h>

#include <llama/lmath.h>

/* ggml_type values, as stored in GGUF tensor descriptors. */
#define LT_F32		0
#define LT_F16		1
#define LT_Q4_0		2
#define LT_Q4_1		3
#define LT_Q5_0		6
#define LT_Q5_1		7
#define LT_Q8_0		8
#define LT_BF16		30

/* Elements per block, for every block-quantised type. */
#define LT_QK		32

/*
 * A 2-D weight matrix kept in its on-disk format.  data points at
 * rows * cols elements in row-major order; nothing is copied.
 */
struct lt_weight {
	const uint8_t *data;
	uint32_t dtype;
	uint32_t rows;		/* output dimension */
	uint32_t cols;		/* input dimension */
};

/*
 * IEEE conversions and little-endian readers
 */

static inline uint32_t lt_getle16(const uint8_t *b)
{
	return (uint32_t) b[0] | ((uint32_t) b[1] << 8);
}

static inline uint32_t lt_getle32(const uint8_t *b)
{
	return (uint32_t) b[0] | ((uint32_t) b[1] << 8)
	       | ((uint32_t) b[2] << 16) | ((uint32_t) b[3] << 24);
}

/* IEEE 754 binary16 bits to double. */
static inline double lt_f16_to_real(uint32_t bits)
{
	uint32_t exp, mant;
	double v;

	bits &= 0xffff;
	exp = (bits >> 10) & 0x1f;
	mant = bits & 0x3ff;
	if (exp == 0x1f)
		v = mant ? LM_NAN : LM_INFINITY;
	else if (exp == 0)
		v = (double) mant * 0x1p-24;	/* zero and subnormals */
	else
		v = lm_from_bits(((uint64_t) (exp - 15 + 1023) << 52)
				 | ((uint64_t) mant << 42));
	return (bits & 0x8000) ? -v : v;
}

/* IEEE 754 binary32 bits to double. */
static inline double lt_f32_to_real(uint32_t bits)
{
	union {
		float f;
		uint32_t u;
	} c;

	c.u = bits;
	return (double) c.f;
}

/* bfloat16 (the top half of a binary32) to double. */
static inline double lt_bf16_to_real(uint32_t bits)
{
	return lt_f32_to_real((bits & 0xffff) << 16);
}

/*
 * Storage layout of each supported type
 */

/* Bytes per 32-element block for block-quantised types, else 0. */
static inline uint32_t lt_block_bytes(uint32_t dtype)
{
	switch (dtype) {
	case LT_Q4_0:
		return 18;	/* f16 scale, 16 nibble bytes */
	case LT_Q4_1:
		return 20;	/* f16 scale, f16 min, 16 nibble bytes */
	case LT_Q5_0:
		return 22;	/* f16 scale, 4 high-bit bytes, 16 nibble bytes */
	case LT_Q5_1:
		return 24;	/* f16 scale, f16 min, 4 high-bit bytes, 16 nibble bytes */
	case LT_Q8_0:
		return 34;	/* f16 scale, 32 int8 */
	default:
		return 0;
	}
}

/* Bytes per element for unquantised types, else 0. */
static inline uint32_t lt_elem_bytes(uint32_t dtype)
{
	switch (dtype) {
	case LT_F32:
		return 4;
	case LT_F16:
	case LT_BF16:
		return 2;
	default:
		return 0;
	}
}

static inline int lt_type_supported(uint32_t dtype)
{
	return lt_block_bytes(dtype) != 0 || lt_elem_bytes(dtype) != 0;
}

/*
 * Bytes occupied by n elements of dtype.  Returns 0 when the type is
 * unsupported or n is not a whole number of blocks.
 */
static inline uint64_t lt_data_bytes(uint32_t dtype, uint64_t n)
{
	uint32_t bb = lt_block_bytes(dtype);

	if (bb != 0)
		return (n % LT_QK) ? 0 : (n / LT_QK) * bb;
	return n * lt_elem_bytes(dtype);
}

/*
 * Decode one block of a block-quantised type into out[LT_QK].
 * dtype must be one for which lt_block_bytes is non-zero.
 */
static inline void lt_dequant_block(uint32_t dtype, const uint8_t *b,
				    double *out)
{
	double d, m;
	uint32_t qh, x0, x1, j;

	switch (dtype) {
	case LT_Q4_0:
		/* w = d * (q - 8), q in 0..15 */
		d = lt_f16_to_real(lt_getle16(b));
		for (j = 0; j < LT_QK / 2; j++) {
			out[j] = d * (double) ((int) (b[2 + j] & 0x0f) - 8);
			out[j + LT_QK / 2] = d * (double) ((int) (b[2 + j] >> 4) - 8);
		}
		break;
	case LT_Q4_1:
		/* w = d * q + m, q in 0..15 */
		d = lt_f16_to_real(lt_getle16(b));
		m = lt_f16_to_real(lt_getle16(b + 2));
		for (j = 0; j < LT_QK / 2; j++) {
			out[j] = d * (double) (b[4 + j] & 0x0f) + m;
			out[j + LT_QK / 2] = d * (double) (b[4 + j] >> 4) + m;
		}
		break;
	case LT_Q5_0:
		/* w = d * (q - 16), q in 0..31; bit i of qh is the fifth
		   bit of element i */
		d = lt_f16_to_real(lt_getle16(b));
		qh = lt_getle32(b + 2);
		for (j = 0; j < LT_QK / 2; j++) {
			x0 = (b[6 + j] & 0x0f) | (((qh >> j) & 1) << 4);
			x1 = (b[6 + j] >> 4) | (((qh >> (j + 16)) & 1) << 4);
			out[j] = d * (double) ((int) x0 - 16);
			out[j + LT_QK / 2] = d * (double) ((int) x1 - 16);
		}
		break;
	case LT_Q5_1:
		/* w = d * q + m, q in 0..31 */
		d = lt_f16_to_real(lt_getle16(b));
		m = lt_f16_to_real(lt_getle16(b + 2));
		qh = lt_getle32(b + 4);
		for (j = 0; j < LT_QK / 2; j++) {
			x0 = (b[8 + j] & 0x0f) | (((qh >> j) & 1) << 4);
			x1 = (b[8 + j] >> 4) | (((qh >> (j + 16)) & 1) << 4);
			out[j] = d * (double) x0 + m;
			out[j + LT_QK / 2] = d * (double) x1 + m;
		}
		break;
	case LT_Q8_0:
		/* w = d * q, q a signed byte */
		d = lt_f16_to_real(lt_getle16(b));
		for (j = 0; j < LT_QK; j++)
			out[j] = d * (double) (int8_t) b[2 + j];
		break;
	default:
		for (j = 0; j < LT_QK; j++)
			out[j] = 0.0;
		break;
	}
}

/*
 * Decode row `row` of wt into out[wt->cols].
 * Returns 0, or -1 when the type is unsupported, the row is out of
 * range, or a block-quantised row is not a whole number of blocks.
 */
static inline int lt_dequant_row(const struct lt_weight *wt, uint32_t row,
				 double *out)
{
	uint32_t bb = lt_block_bytes(wt->dtype);
	const uint8_t *p;
	uint32_t j, blocks;

	if (row >= wt->rows)
		return -1;
	if (bb != 0) {
		if (wt->cols % LT_QK)
			return -1;
		blocks = wt->cols / LT_QK;
		p = wt->data + (size_t) row * blocks * bb;
		for (j = 0; j < blocks; j++)
			lt_dequant_block(wt->dtype, p + (size_t) j * bb,
					 out + (size_t) j * LT_QK);
		return 0;
	}
	switch (wt->dtype) {
	case LT_F32:
		p = wt->data + (size_t) row * wt->cols * 4;
		for (j = 0; j < wt->cols; j++)
			out[j] = lt_f32_to_real(lt_getle32(p + (size_t) j * 4));
		return 0;
	case LT_F16:
		p = wt->data + (size_t) row * wt->cols * 2;
		for (j = 0; j < wt->cols; j++)
			out[j] = lt_f16_to_real(lt_getle16(p + (size_t) j * 2));
		return 0;
	case LT_BF16:
		p = wt->data + (size_t) row * wt->cols * 2;
		for (j = 0; j < wt->cols; j++)
			out[j] = lt_bf16_to_real(lt_getle16(p + (size_t) j * 2));
		return 0;
	default:
		return -1;
	}
}

/*
 * out[rows] = wt[rows, cols] @ inp[cols], decoding weights on the fly.
 * Returns 0, or -1 under the same conditions as lt_dequant_row.
 */
static inline int lt_matvec(const struct lt_weight *wt, double *out,
			    const double *inp)
{
	uint32_t bb = lt_block_bytes(wt->dtype);
	double w[LT_QK];
	const uint8_t *p;
	double acc;
	uint32_t i, j, b, blocks;

	if (bb != 0) {
		if (wt->cols % LT_QK)
			return -1;
		blocks = wt->cols / LT_QK;
		p = wt->data;
		for (i = 0; i < wt->rows; i++) {
			acc = 0.0;
			for (b = 0; b < blocks; b++) {
				lt_dequant_block(wt->dtype, p, w);
				for (j = 0; j < LT_QK; j++)
					acc += w[j] * inp[(size_t) b * LT_QK + j];
				p += bb;
			}
			out[i] = acc;
		}
		return 0;
	}

	p = wt->data;
	switch (wt->dtype) {
	case LT_F32:
		for (i = 0; i < wt->rows; i++) {
			acc = 0.0;
			for (j = 0; j < wt->cols; j++) {
				acc += lt_f32_to_real(lt_getle32(p)) * inp[j];
				p += 4;
			}
			out[i] = acc;
		}
		return 0;
	case LT_F16:
		for (i = 0; i < wt->rows; i++) {
			acc = 0.0;
			for (j = 0; j < wt->cols; j++) {
				acc += lt_f16_to_real(lt_getle16(p)) * inp[j];
				p += 2;
			}
			out[i] = acc;
		}
		return 0;
	case LT_BF16:
		for (i = 0; i < wt->rows; i++) {
			acc = 0.0;
			for (j = 0; j < wt->cols; j++) {
				acc += lt_bf16_to_real(lt_getle16(p)) * inp[j];
				p += 2;
			}
			out[i] = acc;
		}
		return 0;
	default:
		return -1;
	}
}

/*
 * Flat-array operations.  Sizes are element counts.
 */

/* out[i] = x[i] / sqrt(mean(x^2) + eps) * w[i].  out may alias x. */
static inline void lt_rmsnorm(double *out, const double *x, const double *w,
			      uint32_t n, double eps)
{
	double ss = 0.0;
	uint32_t i;

	for (i = 0; i < n; i++)
		ss += x[i] * x[i];
	ss /= (double) n;
	ss += eps;
	ss = 1.0 / lm_sqrt(ss);
	for (i = 0; i < n; i++)
		out[i] = x[i] * ss * w[i];
}

/* Softmax in place over x[0..n).  The maximum is subtracted first, so
   entries of -infinity come out as exactly 0. */
static inline void lt_softmax(double *x, uint32_t n)
{
	double maxv, sum = 0.0;
	uint32_t i;

	if (n == 0)
		return;
	maxv = x[0];
	for (i = 1; i < n; i++)
		if (x[i] > maxv)
			maxv = x[i];
	for (i = 0; i < n; i++) {
		x[i] = lm_exp(x[i] - maxv);
		sum += x[i];
	}
	for (i = 0; i < n; i++)
		x[i] /= sum;
}

/* SiLU in place: x[i] = x[i] * sigmoid(x[i]). */
static inline void lt_silu(double *x, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		x[i] = x[i] / (1.0 + lm_exp(-x[i]));
}

/* dst[i] += src[i] */
static inline void lt_accum(double *dst, const double *src, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		dst[i] += src[i];
}

/* a[i] *= b[i] */
static inline void lt_elmul(double *a, const double *b, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		a[i] *= b[i];
}

/* a[i] *= s */
static inline void lt_scale(double *a, double s, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		a[i] *= s;
}

/* dst[i] = src[i] */
static inline void lt_copy(double *dst, const double *src, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		dst[i] = src[i];
}

/* Dense product: out[n] = w[n, d] @ inp[d]. */
static inline void lt_matmul(double *out, const double *w, const double *inp,
			     uint32_t n, uint32_t d)
{
	double acc;
	uint32_t i, j;

	for (i = 0; i < n; i++) {
		acc = 0.0;
		for (j = 0; j < d; j++)
			acc += w[(size_t) i * d + j] * inp[j];
		out[i] = acc;
	}
}

/*
 * Rotary position embedding, in place, interleaved-pair layout.
 *
 * For pair index i in [0, head_dim / 2):
 *   freq  = theta^(-2i / head_dim) / freq_scale
 *   angle = pos * freq
 * and elements (2i, 2i + 1) of every head are rotated by angle.
 * q has n_heads heads; k has n_kv_heads heads and may be NULL.
 */
static inline void lt_rope(double *q, double *k, int32_t pos,
			   uint32_t n_heads, uint32_t n_kv_heads,
			   uint32_t head_dim, double theta, double freq_scale)
{
	uint32_t half = head_dim / 2;
	double freq, angle, cosv, sinv, x0, x1;
	double *v;
	uint32_t h, i;

	for (i = 0; i < half; i++) {
		freq = lm_pow(theta, -(double) (2 * i) / (double) head_dim)
		       / freq_scale;
		angle = (double) pos * freq;
		cosv = lm_cos(angle);
		sinv = lm_sin(angle);
		for (h = 0; h < n_heads; h++) {
			v = q + (size_t) h * head_dim + 2 * i;
			x0 = v[0];
			x1 = v[1];
			v[0] = x0 * cosv - x1 * sinv;
			v[1] = x0 * sinv + x1 * cosv;
		}
		if (k == NULL)
			continue;
		for (h = 0; h < n_kv_heads; h++) {
			v = k + (size_t) h * head_dim + 2 * i;
			x0 = v[0];
			x1 = v[1];
			v[0] = x0 * cosv - x1 * sinv;
			v[1] = x0 * sinv + x1 * cosv;
		}
	}
}

/*
 * Multi-head attention over a key/value cache, grouped-query aware.
 *
 * For each query head h, with kv head h / (n_heads / n_kv_heads):
 *   score[t] = dot(q_h, kcache[t, kv]) / sqrt(head_dim),  t in 0..pos
 *   a        = softmax(score[0..pos])
 *   xout_h   = sum_t a[t] * vcache[t, kv]
 *
 * xout   [n_heads * head_dim]   output
 * q      [n_heads * head_dim]   query for the current token
 * kcache [(pos + 1) * kv_dim]   keys for positions 0..pos
 * vcache [(pos + 1) * kv_dim]   values for positions 0..pos
 * att    [n_heads * (pos + 1)]  scratch
 */
static inline void lt_mha(double *xout, const double *q,
			  const double *kcache, const double *vcache,
			  double *att, uint32_t n_heads, uint32_t n_kv_heads,
			  uint32_t head_dim, uint32_t pos, uint32_t kv_dim)
{
	uint32_t kv_mul = n_heads / n_kv_heads;
	double scale = 1.0 / lm_sqrt((double) head_dim);
	const double *qh, *kr, *vr;
	double *ah, *xo;
	double score, a;
	uint32_t h, t, i, kv_h;

	for (h = 0; h < n_heads; h++) {
		kv_h = h / kv_mul;
		qh = q + (size_t) h * head_dim;
		ah = att + (size_t) h * (pos + 1);

		for (t = 0; t <= pos; t++) {
			kr = kcache + (size_t) t * kv_dim
			     + (size_t) kv_h * head_dim;
			score = 0.0;
			for (i = 0; i < head_dim; i++)
				score += qh[i] * kr[i];
			ah[t] = score * scale;
		}

		lt_softmax(ah, pos + 1);

		xo = xout + (size_t) h * head_dim;
		for (i = 0; i < head_dim; i++)
			xo[i] = 0.0;
		for (t = 0; t <= pos; t++) {
			vr = vcache + (size_t) t * kv_dim
			     + (size_t) kv_h * head_dim;
			a = ah[t];
			for (i = 0; i < head_dim; i++)
				xo[i] += a * vr[i];
		}
	}
}

#endif /* _LLAMA_TENSOR_H_ */
