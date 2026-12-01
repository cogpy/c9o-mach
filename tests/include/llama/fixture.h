/*
 * Test fixture for the llama port: a GGUF writer and a small synthetic
 * LLaMA model built with it.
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
 * A test module has no file system, so the model is generated in
 * memory.  Its weights are pseudo-random bytes in the on-disk formats,
 * drawn from a fixed integer generator, so every build produces the
 * same image.  scripts/llama-reference.py reads that image with the
 * official gguf package and recomputes the forward pass in numpy; the
 * expected values in tests/test-llama-model.c come from there.
 *
 * The model: dim 32, 2 layers, 4 heads over 2 key/value heads, FFN
 * width 64, context 32.  Between them its tensors use every weight
 * type tensor.h supports.  The vocabulary is SentencePiece-shaped:
 * control tokens, 256 byte tokens and a few scored pieces.
 */

#ifndef _LLAMA_FIXTURE_H_
#define _LLAMA_FIXTURE_H_

#include <stddef.h>
#include <stdint.h>

#include <llama/gguf.h>
#include <llama/tokenizer.h>

/*
 * GGUF writer.  Calls must come in file order: key/values, then tensor
 * descriptors, then ggufw_end_header, then each tensor's data.  A
 * write past the buffer sets `overflow` and is otherwise ignored.
 */
struct ggufw {
	uint8_t *buf;
	size_t cap;
	size_t len;
	int overflow;
	uint32_t alignment;
	uint64_t n_kv;
	uint64_t n_tensors;
	uint64_t data_size;	/* bytes of data section laid out so far */
	size_t data_start;
};

static inline void ggufw_bytes(struct ggufw *w, const void *p, size_t n)
{
	const uint8_t *b = (const uint8_t *) p;
	size_t i;

	if (w->overflow || n > w->cap - w->len) {
		w->overflow = 1;
		return;
	}
	for (i = 0; i < n; i++)
		w->buf[w->len + i] = b[i];
	w->len += n;
}

static inline void ggufw_u8(struct ggufw *w, uint32_t v)
{
	uint8_t b = (uint8_t) v;

	ggufw_bytes(w, &b, 1);
}

static inline void ggufw_u16(struct ggufw *w, uint32_t v)
{
	uint8_t b[2];

	b[0] = (uint8_t) v;
	b[1] = (uint8_t) (v >> 8);
	ggufw_bytes(w, b, 2);
}

static inline void ggufw_u32(struct ggufw *w, uint32_t v)
{
	ggufw_u16(w, v & 0xffff);
	ggufw_u16(w, v >> 16);
}

static inline void ggufw_u64(struct ggufw *w, uint64_t v)
{
	ggufw_u32(w, (uint32_t) v);
	ggufw_u32(w, (uint32_t) (v >> 32));
}

static inline uint32_t ggufw_f32_bits(float f)
{
	union {
		float f;
		uint32_t u;
	} c;

	c.f = f;
	return c.u;
}

static inline void ggufw_f32(struct ggufw *w, float f)
{
	ggufw_u32(w, ggufw_f32_bits(f));
}

static inline void ggufw_f64(struct ggufw *w, double d)
{
	ggufw_u64(w, lm_to_bits(d));
}

static inline void ggufw_str(struct ggufw *w, const char *p, uint32_t n)
{
	ggufw_u64(w, n);
	ggufw_bytes(w, p, n);
}

static inline void ggufw_zstr(struct ggufw *w, const char *z)
{
	uint32_t n = 0;

	while (z[n] != '\0')
		n++;
	ggufw_str(w, z, n);
}

/* Start a key/value: key and value type.  The value follows. */
static inline void ggufw_key(struct ggufw *w, const char *key, uint32_t vtype)
{
	ggufw_zstr(w, key);
	ggufw_u32(w, vtype);
	w->n_kv++;
}

static inline void ggufw_kv_u32(struct ggufw *w, const char *key, uint32_t v)
{
	ggufw_key(w, key, GGUF_UINT32);
	ggufw_u32(w, v);
}

static inline void ggufw_kv_f32(struct ggufw *w, const char *key, float v)
{
	ggufw_key(w, key, GGUF_FLOAT32);
	ggufw_f32(w, v);
}

static inline void ggufw_kv_str(struct ggufw *w, const char *key, const char *z)
{
	ggufw_key(w, key, GGUF_STRING);
	ggufw_zstr(w, z);
}

/* Start an array value; `count` elements of `atype` follow. */
static inline void ggufw_kv_array(struct ggufw *w, const char *key,
				  uint32_t atype, uint64_t count)
{
	ggufw_key(w, key, GGUF_ARRAY);
	ggufw_u32(w, atype);
	ggufw_u64(w, count);
}

/* Write the file header.  An alignment other than the default is
   recorded as general.alignment. */
static inline void ggufw_begin(struct ggufw *w, void *buf, size_t cap,
			       uint32_t version, uint32_t alignment)
{
	w->buf = (uint8_t *) buf;
	w->cap = cap;
	w->len = 0;
	w->overflow = 0;
	w->alignment = alignment;
	w->n_kv = 0;
	w->n_tensors = 0;
	w->data_size = 0;
	w->data_start = 0;

	ggufw_bytes(w, "GGUF", 4);
	ggufw_u32(w, version);
	ggufw_u64(w, 0);	/* tensor count, patched by ggufw_end_header */
	ggufw_u64(w, 0);	/* key/value count, likewise */
	if (alignment != GGUF_DEFAULT_ALIGNMENT)
		ggufw_kv_u32(w, "general.alignment", alignment);
}

/* Describe a tensor of nbytes bytes; returns its data-section offset. */
static inline uint64_t ggufw_tensor(struct ggufw *w, const char *name,
				    uint32_t ndim, const uint64_t *ne,
				    uint32_t dtype, uint64_t nbytes)
{
	uint64_t off = (w->data_size + w->alignment - 1)
		       & ~((uint64_t) w->alignment - 1);
	uint32_t d;

	ggufw_zstr(w, name);
	ggufw_u32(w, ndim);
	for (d = 0; d < ndim; d++)
		ggufw_u64(w, ne[d]);
	ggufw_u32(w, dtype);
	ggufw_u64(w, off);
	w->n_tensors++;
	w->data_size = off + nbytes;
	return off;
}

static inline void ggufw_pad_to(struct ggufw *w, size_t pos)
{
	while (!w->overflow && w->len < pos)
		ggufw_u8(w, 0);
}

/* Patch the counts and pad to the start of the data section. */
static inline void ggufw_end_header(struct ggufw *w)
{
	size_t len = w->len;

	if (w->overflow)
		return;
	w->len = 8;
	ggufw_u64(w, w->n_tensors);
	ggufw_u64(w, w->n_kv);
	w->len = len;
	ggufw_pad_to(w, (len + w->alignment - 1) & ~((size_t) w->alignment - 1));
	w->data_start = w->len;
}

/* Reserve nbytes of tensor data at the given data-section offset.
   Returns where to write them, or NULL on overflow. */
static inline uint8_t *ggufw_data(struct ggufw *w, uint64_t offset,
				  size_t nbytes)
{
	uint8_t *p;

	ggufw_pad_to(w, w->data_start + (size_t) offset);
	if (w->overflow || nbytes > w->cap - w->len) {
		w->overflow = 1;
		return NULL;
	}
	p = w->buf + w->len;
	w->len += nbytes;
	return p;
}

/*
 * Synthetic model
 */

#define FX_DIM		32
#define FX_HIDDEN	64
#define FX_LAYERS	2
#define FX_HEADS	4
#define FX_KV_HEADS	2
#define FX_HEAD_DIM	(FX_DIM / FX_HEADS)
#define FX_KV_DIM	(FX_KV_HEADS * FX_HEAD_DIM)
#define FX_SEQ		32

/* Variants of the model. */
#define FX_TIED		0x1	/* no output.weight: output tied to embedding */
#define FX_ALIGN64	0x2	/* general.alignment = 64 */
#define FX_NO_VOCAB	0x4	/* no tokenizer metadata */

/* Token ids. */
#define FX_TOK_UNK		0
#define FX_TOK_BOS		1
#define FX_TOK_EOS		2
#define FX_TOK_START_HEADER	3
#define FX_TOK_END_HEADER	4
#define FX_TOK_EOT		5
#define FX_TOK_BYTE0		6	/* "<0x00>"; byte b is FX_TOK_BYTE0 + b */
#define FX_TOK_PIECE0		262	/* first entry of fx_pieces */

struct fx_piece {
	const char *text;
	float score;
};

#define FX_SP	"\xe2\x96\x81"		/* U+2581, the SentencePiece space */
#define FX_EACUTE "\xc3\xa9"		/* U+00E9 */

/*
 * Scored pieces.  A multi-character piece is reachable only through
 * pair merges, so each has a chain of shorter pieces leading to it.
 */
static const struct fx_piece fx_pieces[] = {
	{ FX_SP, -1.0f },
	{ "a", -2.0f }, { "b", -2.0f }, { "c", -2.0f }, { "d", -2.0f },
	{ "e", -2.0f }, { "f", -2.0f }, { "g", -2.0f }, { "h", -2.0f },
	{ "i", -2.0f }, { "j", -2.0f }, { "k", -2.0f }, { "l", -2.0f },
	{ "m", -2.0f }, { "n", -2.0f }, { "o", -2.0f }, { "p", -2.0f },
	{ "q", -2.0f }, { "r", -2.0f }, { "s", -2.0f }, { "t", -2.0f },
	{ "u", -2.0f }, { "v", -2.0f }, { "w", -2.0f }, { "x", -2.0f },
	{ "y", -2.0f }, { "z", -2.0f },
	{ ".", -2.0f }, { ",", -2.0f }, { "!", -2.0f }, { "?", -2.0f },
	{ "\n", -2.0f }, { "\n\n", -2.1f },
	{ FX_EACUTE, -6.0f },

	{ "th", -3.0f }, { "he", -3.1f }, { "the", -2.5f },
	{ FX_SP "the", -1.2f }, { FX_SP "t", -2.05f },
	{ "at", -3.2f }, { "ca", -4.0f }, { "cat", -3.05f },
	{ FX_SP "cat", -1.5f },
	{ "sat", -3.3f }, { FX_SP "sat", -1.6f },
	{ "on", -2.8f }, { FX_SP "on", -1.7f },
	{ "mat", -3.4f }, { FX_SP "mat", -1.8f },
	{ "an", -2.6f }, { "in", -2.7f }, { "er", -2.9f },
	{ FX_SP "a", -1.9f },

	{ "ll", -4.7f }, { "hell", -5.3f }, { "hello", -4.05f },
	{ FX_SP "hello", -2.2f },
	{ "or", -3.9f }, { "ld", -5.0f }, { "wor", -5.4f },
	{ "world", -4.5f }, { FX_SP "world", -2.3f },
	{ "caf", -5.6f }, { "caf" FX_EACUTE, -5.05f },
	{ FX_SP "caf" FX_EACUTE, -2.4f },

	{ "st", -3.5f }, { "em", -4.55f }, { "sy", -5.02f },
	{ "stem", -5.5f }, { "system", -4.2f },
	{ "us", -4.4f }, { "user", -4.1f },
	{ "as", -4.3f }, { "ass", -5.1f }, { "ist", -4.6f },
	{ "ant", -4.02f }, { "istant", -5.2f }, { "assistant", -4.8f },
};

#define FX_N_PIECES	((uint32_t) (sizeof(fx_pieces) / sizeof(fx_pieces[0])))
#define FX_VOCAB	(FX_TOK_PIECE0 + FX_N_PIECES)

/* Fixed generator for weight bytes: a 32-bit linear congruential
   step, of which the top 16 bits are used. */
static inline uint32_t fx_rand(uint32_t *state)
{
	*state = *state * 1664525u + 1013904223u;
	return *state >> 16;
}

/* binary16 bits of f, for values binary16 holds exactly. */
static inline uint32_t fx_f16_bits(float f)
{
	uint32_t u = ggufw_f32_bits(f);
	uint32_t sign = (u >> 16) & 0x8000;
	uint32_t exp = (u >> 23) & 0xff;

	if (exp == 0)
		return sign;
	return sign | ((exp - 127 + 15) << 10) | ((u & 0x7fffff) >> 13);
}

static inline void fx_put16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t) v;
	p[1] = (uint8_t) (v >> 8);
}

static inline void fx_put32(uint8_t *p, uint32_t v)
{
	fx_put16(p, v & 0xffff);
	fx_put16(p + 2, v >> 16);
}

/*
 * Fill dst with n elements of dtype.  Unquantised values are small
 * dyadic fractions, centred on 1 for a normalisation gain and on 0
 * otherwise; quantised blocks get a small scale and random codes.
 * Every value is exact in its format and in binary32.
 */
static inline void fx_fill(uint8_t *dst, uint32_t dtype, uint32_t n,
			   int gain, uint32_t *seed)
{
	uint32_t bb = lt_block_bytes(dtype);
	uint32_t i, j, r, d;
	float f;

	if (bb == 0) {
		for (i = 0; i < n; i++) {
			r = fx_rand(seed);
			if (gain)
				f = 1.0f + (float) ((int) (r % 16) - 8) / 64.0f;
			else
				f = (float) ((int) (r % 256) - 128) / 512.0f;
			if (dtype == LT_F32)
				fx_put32(dst + (size_t) i * 4, ggufw_f32_bits(f));
			else if (dtype == LT_F16)
				fx_put16(dst + (size_t) i * 2, fx_f16_bits(f));
			else
				fx_put16(dst + (size_t) i * 2,
					 ggufw_f32_bits(f) >> 16);
		}
		return;
	}

	for (i = 0; i < n / LT_QK; i++, dst += bb) {
		d = 1 + fx_rand(seed) % 4;
		for (j = 2; j < bb; j++)
			dst[j] = (uint8_t) fx_rand(seed);
		switch (dtype) {
		case LT_Q8_0:
			fx_put16(dst, fx_f16_bits((float) d / 1024.0f));
			break;
		case LT_Q4_0:
			fx_put16(dst, fx_f16_bits((float) d / 64.0f));
			break;
		case LT_Q4_1:
			fx_put16(dst, fx_f16_bits((float) d / 64.0f));
			fx_put16(dst + 2, fx_f16_bits(-(float) (d * 15) / 128.0f));
			break;
		case LT_Q5_0:
			fx_put16(dst, fx_f16_bits((float) d / 128.0f));
			break;
		default:	/* LT_Q5_1 */
			fx_put16(dst, fx_f16_bits((float) d / 128.0f));
			fx_put16(dst + 2, fx_f16_bits(-(float) (d * 31) / 256.0f));
			break;
		}
	}
}

/* One tensor of the model. */
struct fx_tensor {
	const char *name;
	uint32_t rows;		/* 0 for a vector */
	uint32_t cols;
	uint32_t dtype;
};

static const struct fx_tensor fx_tensors[] = {
	{ "token_embd.weight", FX_VOCAB, FX_DIM, LT_Q8_0 },
	{ "output_norm.weight", 0, FX_DIM, LT_F32 },

	{ "blk.0.attn_norm.weight", 0, FX_DIM, LT_F32 },
	{ "blk.0.ffn_norm.weight", 0, FX_DIM, LT_BF16 },
	{ "blk.0.attn_q.weight", FX_DIM, FX_DIM, LT_F32 },
	{ "blk.0.attn_k.weight", FX_KV_DIM, FX_DIM, LT_F16 },
	{ "blk.0.attn_v.weight", FX_KV_DIM, FX_DIM, LT_BF16 },
	{ "blk.0.attn_output.weight", FX_DIM, FX_DIM, LT_Q4_0 },
	{ "blk.0.ffn_gate.weight", FX_HIDDEN, FX_DIM, LT_Q4_1 },
	{ "blk.0.ffn_up.weight", FX_HIDDEN, FX_DIM, LT_Q5_0 },
	{ "blk.0.ffn_down.weight", FX_DIM, FX_HIDDEN, LT_Q5_1 },

	{ "blk.1.attn_norm.weight", 0, FX_DIM, LT_F16 },
	{ "blk.1.ffn_norm.weight", 0, FX_DIM, LT_Q8_0 },
	{ "blk.1.attn_q.weight", FX_DIM, FX_DIM, LT_Q8_0 },
	{ "blk.1.attn_k.weight", FX_KV_DIM, FX_DIM, LT_Q4_0 },
	{ "blk.1.attn_v.weight", FX_KV_DIM, FX_DIM, LT_Q5_0 },
	{ "blk.1.attn_output.weight", FX_DIM, FX_DIM, LT_F16 },
	{ "blk.1.ffn_gate.weight", FX_HIDDEN, FX_DIM, LT_Q5_1 },
	{ "blk.1.ffn_up.weight", FX_HIDDEN, FX_DIM, LT_Q4_1 },
	{ "blk.1.ffn_down.weight", FX_DIM, FX_HIDDEN, LT_F32 },

	/* Last, so that FX_TIED can leave it out. */
	{ "output.weight", FX_VOCAB, FX_DIM, LT_Q5_0 },
};

#define FX_N_TENSORS	((uint32_t) (sizeof(fx_tensors) / sizeof(fx_tensors[0])))

static inline int fx_is_gain(const struct fx_tensor *t)
{
	return t->rows == 0;
}

static inline void fx_write_vocab(struct ggufw *w)
{
	static const char hex[] = "0123456789ABCDEF";
	char name[6];
	uint32_t i;

	ggufw_kv_str(w, "tokenizer.ggml.model", "llama");

	ggufw_kv_array(w, "tokenizer.ggml.tokens", GGUF_STRING, FX_VOCAB);
	ggufw_zstr(w, "<unk>");
	ggufw_zstr(w, "<s>");
	ggufw_zstr(w, "</s>");
	ggufw_zstr(w, "<|start_header_id|>");
	ggufw_zstr(w, "<|end_header_id|>");
	ggufw_zstr(w, "<|eot_id|>");
	name[0] = '<';
	name[1] = '0';
	name[2] = 'x';
	name[5] = '>';
	for (i = 0; i < 256; i++) {
		name[3] = hex[i >> 4];
		name[4] = hex[i & 0xf];
		ggufw_str(w, name, 6);
	}
	for (i = 0; i < FX_N_PIECES; i++)
		ggufw_zstr(w, fx_pieces[i].text);

	ggufw_kv_array(w, "tokenizer.ggml.scores", GGUF_FLOAT32, FX_VOCAB);
	for (i = 0; i < FX_TOK_PIECE0; i++)
		ggufw_f32(w, 0.0f);
	for (i = 0; i < FX_N_PIECES; i++)
		ggufw_f32(w, fx_pieces[i].score);

	ggufw_kv_array(w, "tokenizer.ggml.token_type", GGUF_INT32, FX_VOCAB);
	ggufw_u32(w, LTK_UNKNOWN);
	for (i = FX_TOK_BOS; i <= FX_TOK_EOT; i++)
		ggufw_u32(w, LTK_CONTROL);
	for (i = 0; i < 256; i++)
		ggufw_u32(w, LTK_BYTE);
	for (i = 0; i < FX_N_PIECES; i++)
		ggufw_u32(w, LTK_NORMAL);

	ggufw_kv_u32(w, "tokenizer.ggml.bos_token_id", FX_TOK_BOS);
	ggufw_kv_u32(w, "tokenizer.ggml.eos_token_id", FX_TOK_EOS);
	ggufw_kv_u32(w, "tokenizer.ggml.unknown_token_id", FX_TOK_UNK);
}

/*
 * Build the model image into buf[cap].  Returns its size in bytes, or
 * 0 when cap is too small.
 */
static inline size_t fx_build_model(void *buf, size_t cap, unsigned flags)
{
	struct ggufw w;
	uint64_t off[FX_N_TENSORS];
	uint64_t ne[2];
	uint32_t n_tensors = (flags & FX_TIED) ? FX_N_TENSORS - 1 : FX_N_TENSORS;
	uint32_t seed = 0x9c0ffee1u;
	const struct fx_tensor *t;
	uint32_t i, n;
	uint8_t *p;

	ggufw_begin(&w, buf, cap, 3, (flags & FX_ALIGN64) ? 64 : 32);

	ggufw_kv_str(&w, "general.architecture", "llama");
	ggufw_kv_str(&w, "general.name", "c9o-mach llama fixture");
	ggufw_kv_u32(&w, "llama.embedding_length", FX_DIM);
	ggufw_kv_u32(&w, "llama.block_count", FX_LAYERS);
	ggufw_kv_u32(&w, "llama.attention.head_count", FX_HEADS);
	ggufw_kv_u32(&w, "llama.attention.head_count_kv", FX_KV_HEADS);
	ggufw_kv_u32(&w, "llama.feed_forward_length", FX_HIDDEN);
	ggufw_kv_u32(&w, "llama.context_length", FX_SEQ);
	ggufw_kv_f32(&w, "llama.rope.freq_base", 10000.0f);
	ggufw_kv_f32(&w, "llama.attention.layer_norm_rms_epsilon", 1.0e-5f);
	ggufw_kv_u32(&w, "llama.vocab_size", FX_VOCAB);
	if (!(flags & FX_NO_VOCAB))
		fx_write_vocab(&w);

	for (i = 0; i < n_tensors; i++) {
		t = &fx_tensors[i];
		n = (t->rows ? t->rows : 1) * t->cols;
		ne[0] = t->cols;
		ne[1] = t->rows;
		off[i] = ggufw_tensor(&w, t->name, t->rows ? 2 : 1, ne, t->dtype,
				      lt_data_bytes(t->dtype, n));
	}
	ggufw_end_header(&w);

	for (i = 0; i < n_tensors; i++) {
		t = &fx_tensors[i];
		n = (t->rows ? t->rows : 1) * t->cols;
		p = ggufw_data(&w, off[i], (size_t) lt_data_bytes(t->dtype, n));
		if (p == NULL)
			return 0;
		fx_fill(p, t->dtype, n, fx_is_gain(t), &seed);
	}
	return w.overflow ? 0 : w.len;
}

/* FNV-1a, 32 bits. */
static inline uint32_t fx_checksum(const void *buf, size_t n)
{
	const uint8_t *p = (const uint8_t *) buf;
	uint32_t h = 2166136261u;
	size_t i;

	for (i = 0; i < n; i++) {
		h ^= p[i];
		h *= 16777619u;
	}
	return h;
}

#endif /* _LLAMA_FIXTURE_H_ */
