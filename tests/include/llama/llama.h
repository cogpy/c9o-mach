/*
 * LLaMA transformer inference for freestanding Mach test modules:
 * model loading from a GGUF image, the forward pass, and text
 * generation.
 *
 * Architecture (LLaMA 2/3): pre-norm with RMSNorm, grouped-query
 * attention with rotary position embeddings and a key/value cache,
 * and a SwiGLU feed-forward block.
 *
 * Copyright (C) 2026 llama.limbo authors
 *
 * Ported to C from llama.limbo (lib/llama.b, module/llama.m),
 * https://github.com/cogpy/llama.limbo.  That project is licensed
 * under the GNU Affero General Public License version 3; this file is
 * a derivative work and is distributed under the same license.  The
 * license text is in LICENSE.AGPL-3.0 beside this file.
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
 *   - Weights stay in the GGUF image in their stored format.  The
 *     embedding table is decoded one row per token instead of being
 *     expanded to float64 at load, and a tied output layer shares the
 *     embedding tensor instead of a converted copy.
 *   - Every tensor's shape, type and extent is checked at load.
 *   - All memory comes from a caller-provided arena.
 *   - Streaming delivers tokens through a callback instead of a channel.
 *   - Generation stops before the end-of-sequence token rather than
 *     appending its text, and also stops at <|eot_id|>.
 *   - The chat helper tokenises its template with special-token
 *     parsing, so the header and end-of-turn markers become their
 *     control tokens.
 */

#ifndef _LLAMA_LLAMA_H_
#define _LLAMA_LLAMA_H_

#include <stddef.h>
#include <stdint.h>

#include <llama/lmath.h>
#include <llama/tensor.h>
#include <llama/gguf.h>
#include <llama/tokenizer.h>
#include <llama/sampler.h>

/* Error codes.  ll_strerror names them. */
#define LL_OK		0
#define LL_E_GGUF	(-1)	/* the image is not a usable GGUF file */
#define LL_E_NOMEM	(-2)	/* the arena is exhausted */
#define LL_E_CONFIG	(-3)	/* a hyper-parameter is missing or impossible */
#define LL_E_TENSOR	(-4)	/* a tensor is missing, misshapen or unsupported */
#define LL_E_VOCAB	(-5)	/* the tokenizer metadata is inconsistent */
#define LL_E_TOKEN	(-6)	/* a token id or position is out of range */
#define LL_E_SAMPLE	(-7)	/* the sampler could not draw a token */
#define LL_E_SPACE	(-8)	/* the output buffer is too small */

/* Why the last generation ended. */
#define LL_STOP_NONE		0
#define LL_STOP_EOS		1	/* end-of-sequence or end-of-turn token */
#define LL_STOP_LENGTH		2	/* max_tokens reached */
#define LL_STOP_CONTEXT		3	/* context window full */
#define LL_STOP_CALLBACK	4	/* the callback asked to stop */

/* Upper bounds on hyper-parameters, chosen so that no size computed
   from them can overflow 64 bits. */
#define LL_MAX_DIM	(1u << 20)
#define LL_MAX_LAYERS	(1u << 12)
#define LL_MAX_SEQ	(1u << 24)
#define LL_MAX_VOCAB	(1u << 24)

#define LL_NAME_MAX	64

/*
 * Bump allocator.  Nothing is ever freed individually; a caller may
 * save `used` and restore it to release everything allocated since.
 */
struct ll_arena {
	uint8_t *base;
	size_t size;
	size_t used;
};

static inline void ll_arena_init(struct ll_arena *a, void *mem, size_t size)
{
	a->base = (uint8_t *) mem;
	a->size = size;
	a->used = 0;
}

/* count objects of elem bytes each, aligned to 8 bytes.  Returns NULL
   when the arena cannot hold them. */
static inline void *ll_alloc(struct ll_arena *a, uint64_t count, uint64_t elem)
{
	uintptr_t p = ((uintptr_t) a->base + a->used + 7) & ~(uintptr_t) 7;
	size_t start = (size_t) (p - (uintptr_t) a->base);
	uint64_t bytes;

	if (elem != 0 && count > 0xffffffffffffffffULL / elem)
		return NULL;
	bytes = count * elem;
	if (start > a->size || bytes > (uint64_t) (a->size - start))
		return NULL;
	a->used = start + (size_t) bytes;
	return a->base + start;
}

/* Hyper-parameters, read from the GGUF metadata. */
struct ll_config {
	uint32_t dim;		/* llama.embedding_length */
	uint32_t hidden_dim;	/* llama.feed_forward_length */
	uint32_t n_layers;	/* llama.block_count */
	uint32_t n_heads;	/* llama.attention.head_count */
	uint32_t n_kv_heads;	/* llama.attention.head_count_kv */
	uint32_t vocab_size;	/* token count */
	uint32_t seq_len;	/* llama.context_length, possibly clamped */
	double rope_theta;	/* llama.rope.freq_base */
	double rope_freq_scale;	/* llama.rope.scaling.factor */
	double norm_eps;	/* llama.attention.layer_norm_rms_epsilon */

	/* derived */
	uint32_t head_dim;	/* dim / n_heads */
	uint32_t kv_dim;	/* n_kv_heads * head_dim */
	uint32_t kv_mul;	/* n_heads / n_kv_heads */
};

struct ll_layer {
	double *attn_norm;		/* [dim] */
	struct lt_weight wq;		/* [dim, dim] */
	struct lt_weight wk;		/* [kv_dim, dim] */
	struct lt_weight wv;		/* [kv_dim, dim] */
	struct lt_weight wo;		/* [dim, dim] */

	double *ffn_norm;		/* [dim] */
	struct lt_weight wgate;		/* [hidden_dim, dim] */
	struct lt_weight wup;		/* [hidden_dim, dim] */
	struct lt_weight wdown;		/* [dim, hidden_dim] */
};

struct ll_weights {
	struct lt_weight token_embedding;	/* [vocab_size, dim] */
	double *output_norm;			/* [dim] */
	struct lt_weight output;		/* [vocab_size, dim] */
	struct ll_layer *layers;		/* [n_layers] */
};

/* Working buffers, reused across forward passes. */
struct ll_state {
	double *x;		/* residual stream [dim] */
	double *xb;		/* [dim] */
	double *xb2;		/* [dim] */
	double *hb;		/* [hidden_dim] */
	double *hb2;		/* [hidden_dim] */
	double *q;		/* [dim] */
	double *k;		/* [kv_dim] */
	double *v;		/* [kv_dim] */
	double *att;		/* [n_heads * seq_len] */
	double *logits;		/* [vocab_size] */
	double *k_cache;	/* [n_layers * seq_len * kv_dim] */
	double *v_cache;	/* [n_layers * seq_len * kv_dim] */
};

struct ll_model {
	struct gguf_model gguf;
	struct ll_config cfg;
	struct ll_weights w;
	struct ll_state s;
	struct ltk_vocab vocab;
	struct ll_arena *arena;

	int32_t eot_id;			/* end-of-turn token, or -1 */
	char *piece;			/* decode buffer for one token */
	uint32_t piece_cap;

	int stop;			/* LL_STOP_* of the last generation */
	int gguf_err;			/* GGUF_E_* behind an LL_E_GGUF */
	char err_name[LL_NAME_MAX];	/* key or tensor behind an error */
};

/*
 * Called once per generated token with the token id and its decoded
 * text (not NUL-terminated).  A non-zero return stops generation.
 */
typedef int (*ll_emit_fn)(void *arg, int32_t token, const char *piece,
			  uint32_t len);

static inline const char *ll_strerror(int err)
{
	switch (err) {
	case LL_OK:
		return "ok";
	case LL_E_GGUF:
		return "not a usable GGUF image";
	case LL_E_NOMEM:
		return "arena exhausted";
	case LL_E_CONFIG:
		return "bad hyper-parameter";
	case LL_E_TENSOR:
		return "tensor missing, misshapen or unsupported";
	case LL_E_VOCAB:
		return "inconsistent tokenizer metadata";
	case LL_E_TOKEN:
		return "token or position out of range";
	case LL_E_SAMPLE:
		return "sampling failed";
	case LL_E_SPACE:
		return "output buffer too small";
	default:
		return "unknown error";
	}
}

static inline uint32_t ll_strlen(const char *z)
{
	uint32_t n = 0;

	while (z[n] != '\0')
		n++;
	return n;
}

/* Record which key or tensor an error is about; returns err. */
static inline int ll_fail(struct ll_model *m, int err, const char *name)
{
	uint32_t i;

	for (i = 0; i + 1 < LL_NAME_MAX && name[i] != '\0'; i++)
		m->err_name[i] = name[i];
	m->err_name[i] = '\0';
	return err;
}

/* Decimal digits of v into buf; returns their count (at most 10). */
static inline uint32_t ll_utoa(uint32_t v, char *buf)
{
	char tmp[10];
	uint32_t n = 0, i;

	do {
		tmp[n++] = (char) ('0' + v % 10);
		v /= 10;
	} while (v != 0);
	for (i = 0; i < n; i++)
		buf[i] = tmp[n - 1 - i];
	return n;
}

/* "blk.<layer>.<suffix>" into buf[LL_NAME_MAX]. */
static inline void ll_layer_name(char *buf, uint32_t layer, const char *suffix)
{
	uint32_t n = 0, i;

	buf[n++] = 'b';
	buf[n++] = 'l';
	buf[n++] = 'k';
	buf[n++] = '.';
	n += ll_utoa(layer, buf + n);
	buf[n++] = '.';
	for (i = 0; suffix[i] != '\0' && n + 1 < LL_NAME_MAX; i++)
		buf[n++] = suffix[i];
	buf[n] = '\0';
}

/* Read an integer hyper-parameter and check it lies in [1, max]. */
static inline int ll_get_dim(struct ll_model *m, const char *key, int64_t def,
			     uint32_t max, uint32_t *out)
{
	int64_t v = gguf_get_int(&m->gguf, key, def);

	if (v < 1 || v > (int64_t) max)
		return ll_fail(m, LL_E_CONFIG, key);
	*out = (uint32_t) v;
	return LL_OK;
}

static inline int ll_load_config(struct ll_model *m, uint32_t max_seq_len)
{
	const struct gguf_model *g = &m->gguf;
	struct ll_config *c = &m->cfg;
	int err;

	err = ll_get_dim(m, "llama.embedding_length", 4096, LL_MAX_DIM, &c->dim);
	if (err == LL_OK)
		err = ll_get_dim(m, "llama.block_count", 32, LL_MAX_LAYERS,
				 &c->n_layers);
	if (err == LL_OK)
		err = ll_get_dim(m, "llama.attention.head_count", 32, c->dim,
				 &c->n_heads);
	if (err == LL_OK)
		err = ll_get_dim(m, "llama.attention.head_count_kv", c->n_heads,
				 c->n_heads, &c->n_kv_heads);
	if (err == LL_OK)
		err = ll_get_dim(m, "llama.feed_forward_length", 11008,
				 LL_MAX_DIM, &c->hidden_dim);
	if (err == LL_OK)
		err = ll_get_dim(m, "llama.context_length", 4096, LL_MAX_SEQ,
				 &c->seq_len);
	if (err != LL_OK)
		return err;

	if (c->dim % c->n_heads != 0)
		return ll_fail(m, LL_E_CONFIG, "llama.attention.head_count");
	if (c->n_heads % c->n_kv_heads != 0)
		return ll_fail(m, LL_E_CONFIG, "llama.attention.head_count_kv");
	if (max_seq_len != 0 && c->seq_len > max_seq_len)
		c->seq_len = max_seq_len;

	c->rope_theta = gguf_get_float(g, "llama.rope.freq_base", 10000.0);
	if (!(c->rope_theta > 0.0) || lm_isinf(c->rope_theta))
		return ll_fail(m, LL_E_CONFIG, "llama.rope.freq_base");
	/* A scale of zero or less is meaningless; treat it as no scaling. */
	c->rope_freq_scale = gguf_get_float(g, "llama.rope.scaling.factor", 1.0);
	if (!(c->rope_freq_scale > 0.0) || lm_isinf(c->rope_freq_scale))
		c->rope_freq_scale = 1.0;
	c->norm_eps = gguf_get_float(g, "llama.attention.layer_norm_rms_epsilon",
				     1.0e-5);
	if (!(c->norm_eps >= 0.0) || lm_isinf(c->norm_eps))
		return ll_fail(m, LL_E_CONFIG,
			       "llama.attention.layer_norm_rms_epsilon");

	c->head_dim = c->dim / c->n_heads;
	c->kv_dim = c->n_kv_heads * c->head_dim;
	c->kv_mul = c->n_heads / c->n_kv_heads;
	return LL_OK;
}

/* A token id from the metadata, or -1 when absent or out of range. */
static inline int32_t ll_get_token_id(const struct ll_model *m, const char *key,
				      int64_t def, uint32_t n)
{
	int64_t v = gguf_get_int(&m->gguf, key, def);

	if (v < 0 || v >= (int64_t) n)
		return -1;
	return (int32_t) v;
}

/*
 * Build the vocabulary from tokenizer.ggml.*.  Without a token list
 * the tokens are the decimal numbers 0..n-1, n taken from
 * llama.vocab_size or else from the embedding table; without scores,
 * token i scores -i.
 */
static inline int ll_load_vocab(struct ll_model *m)
{
	const struct gguf_model *g = &m->gguf;
	struct ll_arena *a = m->arena;
	const struct gguf_kv *toks_kv, *scr_kv, *type_kv;
	const struct gguf_tensor *emb;
	struct gguf_str_iter it = { NULL, 0 };
	struct gguf_str str;
	struct ltk_tok *toks;
	double *scores;
	int32_t *types = NULL;
	uint32_t *index;
	char *digits;
	int64_t iv;
	uint64_t n64;
	uint32_t n, i, max_len = 0;

	toks_kv = gguf_find_kv(g, "tokenizer.ggml.tokens");
	if (toks_kv != NULL) {
		if (gguf_str_iter_init(toks_kv, &it) != 0)
			return ll_fail(m, LL_E_VOCAB, "tokenizer.ggml.tokens");
		n64 = toks_kv->acount;
	} else if (gguf_find_kv(g, "llama.vocab_size") != NULL) {
		iv = gguf_get_int(g, "llama.vocab_size", 0);
		n64 = iv > 0 ? (uint64_t) iv : 0;
	} else {
		emb = gguf_find_tensor(g, "token_embd.weight");
		n64 = (emb != NULL && emb->ndim == 2) ? emb->ne[1] : 0;
	}
	if (n64 < 1 || n64 > LL_MAX_VOCAB)
		return ll_fail(m, LL_E_VOCAB, "tokenizer.ggml.tokens");
	n = (uint32_t) n64;

	toks = (struct ltk_tok *) ll_alloc(a, n, sizeof(*toks));
	scores = (double *) ll_alloc(a, n, sizeof(*scores));
	index = (uint32_t *) ll_alloc(a, n, sizeof(*index));
	if (toks == NULL || scores == NULL || index == NULL)
		return LL_E_NOMEM;

	if (toks_kv != NULL) {
		for (i = 0; i < n; i++) {
			if (!gguf_str_iter_next(&it, &str))
				return ll_fail(m, LL_E_VOCAB,
					       "tokenizer.ggml.tokens");
			toks[i].p = str.p;
			toks[i].n = str.n;
			if (str.n > max_len)
				max_len = str.n;
		}
	} else {
		digits = (char *) ll_alloc(a, n, 10);
		if (digits == NULL)
			return LL_E_NOMEM;
		for (i = 0; i < n; i++) {
			toks[i].p = digits + (size_t) i * 10;
			toks[i].n = ll_utoa(i, digits + (size_t) i * 10);
		}
		max_len = 10;
	}

	scr_kv = gguf_find_kv(g, "tokenizer.ggml.scores");
	if (scr_kv != NULL) {
		if (scr_kv->vtype != GGUF_ARRAY || scr_kv->acount != n)
			return ll_fail(m, LL_E_VOCAB, "tokenizer.ggml.scores");
		for (i = 0; i < n; i++)
			if (gguf_arr_float(scr_kv, i, &scores[i]) != 0)
				return ll_fail(m, LL_E_VOCAB,
					       "tokenizer.ggml.scores");
	} else {
		for (i = 0; i < n; i++)
			scores[i] = -(double) i;
	}

	type_kv = gguf_find_kv(g, "tokenizer.ggml.token_type");
	if (type_kv != NULL) {
		if (type_kv->vtype != GGUF_ARRAY || type_kv->acount != n)
			return ll_fail(m, LL_E_VOCAB, "tokenizer.ggml.token_type");
		types = (int32_t *) ll_alloc(a, n, sizeof(*types));
		if (types == NULL)
			return LL_E_NOMEM;
		for (i = 0; i < n; i++) {
			if (gguf_arr_int(type_kv, i, &iv) != 0)
				return ll_fail(m, LL_E_VOCAB,
					       "tokenizer.ggml.token_type");
			types[i] = (int32_t) iv;
		}
	}

	ltk_vocab_init(&m->vocab, toks, scores, types, n,
		       ll_get_token_id(m, "tokenizer.ggml.bos_token_id", 1, n),
		       ll_get_token_id(m, "tokenizer.ggml.eos_token_id", 2, n),
		       index);
	m->vocab.unk_id = ll_get_token_id(m, "tokenizer.ggml.unknown_token_id",
					  0, n);
	m->vocab.pad_id = ll_get_token_id(m, "tokenizer.ggml.padding_token_id",
					  -1, n);

	/* SentencePiece vocabularies spell a space as U+2581 and expect
	   the text to start with one. */
	if (gguf_str_eq(gguf_get_str(g, "tokenizer.ggml.model"), "llama")) {
		m->vocab.escape_spaces = 1;
		m->vocab.add_space_prefix =
			gguf_get_int(g, "tokenizer.ggml.add_space_prefix", 1) != 0;
	}

	m->eot_id = ll_get_token_id(m, "tokenizer.ggml.eot_token_id", -1, n);
	if (m->eot_id < 0)
		m->eot_id = ltk_find(&m->vocab, "<|eot_id|>", 10);

	m->piece_cap = max_len + 1;
	m->piece = (char *) ll_alloc(a, m->piece_cap, 1);
	if (m->piece == NULL)
		return LL_E_NOMEM;

	m->cfg.vocab_size = n;
	return LL_OK;
}

/* Bind a [rows, cols] matrix to its tensor in the image.  GGUF lists
   dimensions innermost first, so the tensor must be {cols, rows}. */
static inline int ll_load_mat(struct ll_model *m, const char *name,
			      uint32_t rows, uint32_t cols, struct lt_weight *wt)
{
	const struct gguf_tensor *t = gguf_find_tensor(&m->gguf, name);
	const uint8_t *data;

	if (t == NULL || t->ndim != 2 || t->ne[0] != cols || t->ne[1] != rows)
		return ll_fail(m, LL_E_TENSOR, name);
	if (lt_block_bytes(t->dtype) != 0 && cols % LT_QK != 0)
		return ll_fail(m, LL_E_TENSOR, name);
	data = gguf_tensor_data(&m->gguf, t);
	if (data == NULL)
		return ll_fail(m, LL_E_TENSOR, name);
	wt->data = data;
	wt->dtype = t->dtype;
	wt->rows = rows;
	wt->cols = cols;
	return LL_OK;
}

/* Decode an n-element vector into arena memory. */
static inline int ll_load_vec(struct ll_model *m, const char *name, uint32_t n,
			      double **out)
{
	const struct gguf_tensor *t = gguf_find_tensor(&m->gguf, name);
	struct lt_weight wt;

	if (t == NULL || t->ndim != 1 || t->ne[0] != n)
		return ll_fail(m, LL_E_TENSOR, name);
	wt.data = gguf_tensor_data(&m->gguf, t);
	if (wt.data == NULL)
		return ll_fail(m, LL_E_TENSOR, name);
	wt.dtype = t->dtype;
	wt.rows = 1;
	wt.cols = n;
	*out = (double *) ll_alloc(m->arena, n, sizeof(double));
	if (*out == NULL)
		return LL_E_NOMEM;
	if (lt_dequant_row(&wt, 0, *out) != 0)
		return ll_fail(m, LL_E_TENSOR, name);
	return LL_OK;
}

static inline int ll_load_layer(struct ll_model *m, uint32_t l)
{
	const struct ll_config *c = &m->cfg;
	struct ll_layer *ly = &m->w.layers[l];
	char name[LL_NAME_MAX];
	int err;

	ll_layer_name(name, l, "attn_norm.weight");
	err = ll_load_vec(m, name, c->dim, &ly->attn_norm);
	if (err != LL_OK)
		return err;
	ll_layer_name(name, l, "ffn_norm.weight");
	err = ll_load_vec(m, name, c->dim, &ly->ffn_norm);
	if (err != LL_OK)
		return err;

	ll_layer_name(name, l, "attn_q.weight");
	err = ll_load_mat(m, name, c->dim, c->dim, &ly->wq);
	if (err != LL_OK)
		return err;
	ll_layer_name(name, l, "attn_k.weight");
	err = ll_load_mat(m, name, c->kv_dim, c->dim, &ly->wk);
	if (err != LL_OK)
		return err;
	ll_layer_name(name, l, "attn_v.weight");
	err = ll_load_mat(m, name, c->kv_dim, c->dim, &ly->wv);
	if (err != LL_OK)
		return err;
	ll_layer_name(name, l, "attn_output.weight");
	err = ll_load_mat(m, name, c->dim, c->dim, &ly->wo);
	if (err != LL_OK)
		return err;

	ll_layer_name(name, l, "ffn_gate.weight");
	err = ll_load_mat(m, name, c->hidden_dim, c->dim, &ly->wgate);
	if (err != LL_OK)
		return err;
	ll_layer_name(name, l, "ffn_up.weight");
	err = ll_load_mat(m, name, c->hidden_dim, c->dim, &ly->wup);
	if (err != LL_OK)
		return err;
	ll_layer_name(name, l, "ffn_down.weight");
	return ll_load_mat(m, name, c->dim, c->hidden_dim, &ly->wdown);
}

static inline int ll_load_weights(struct ll_model *m)
{
	const struct ll_config *c = &m->cfg;
	struct ll_weights *w = &m->w;
	uint32_t l;
	int err;

	err = ll_load_mat(m, "token_embd.weight", c->vocab_size, c->dim,
			  &w->token_embedding);
	if (err != LL_OK)
		return err;
	err = ll_load_vec(m, "output_norm.weight", c->dim, &w->output_norm);
	if (err != LL_OK)
		return err;

	/* Without output.weight the output layer is tied to the
	   embedding table. */
	if (gguf_find_tensor(&m->gguf, "output.weight") == NULL) {
		w->output = w->token_embedding;
	} else {
		err = ll_load_mat(m, "output.weight", c->vocab_size, c->dim,
				  &w->output);
		if (err != LL_OK)
			return err;
	}

	w->layers = (struct ll_layer *) ll_alloc(m->arena, c->n_layers,
						 sizeof(*w->layers));
	if (w->layers == NULL)
		return LL_E_NOMEM;
	for (l = 0; l < c->n_layers; l++) {
		err = ll_load_layer(m, l);
		if (err != LL_OK)
			return err;
	}
	return LL_OK;
}

static inline int ll_alloc_state(struct ll_model *m)
{
	const struct ll_config *c = &m->cfg;
	struct ll_state *s = &m->s;
	struct ll_arena *a = m->arena;
	uint64_t cache = (uint64_t) c->n_layers * c->seq_len;

	s->x = (double *) ll_alloc(a, c->dim, sizeof(double));
	s->xb = (double *) ll_alloc(a, c->dim, sizeof(double));
	s->xb2 = (double *) ll_alloc(a, c->dim, sizeof(double));
	s->hb = (double *) ll_alloc(a, c->hidden_dim, sizeof(double));
	s->hb2 = (double *) ll_alloc(a, c->hidden_dim, sizeof(double));
	s->q = (double *) ll_alloc(a, c->dim, sizeof(double));
	s->k = (double *) ll_alloc(a, c->kv_dim, sizeof(double));
	s->v = (double *) ll_alloc(a, c->kv_dim, sizeof(double));
	s->att = (double *) ll_alloc(a, (uint64_t) c->n_heads * c->seq_len,
				     sizeof(double));
	s->logits = (double *) ll_alloc(a, c->vocab_size, sizeof(double));
	s->k_cache = (double *) ll_alloc(a, cache,
					 (uint64_t) c->kv_dim * sizeof(double));
	s->v_cache = (double *) ll_alloc(a, cache,
					 (uint64_t) c->kv_dim * sizeof(double));
	if (s->x == NULL || s->xb == NULL || s->xb2 == NULL || s->hb == NULL
	    || s->hb2 == NULL || s->q == NULL || s->k == NULL || s->v == NULL
	    || s->att == NULL || s->logits == NULL || s->k_cache == NULL
	    || s->v_cache == NULL)
		return LL_E_NOMEM;
	return LL_OK;
}

/*
 * Load a model from a GGUF image.
 *
 * The image must stay mapped while the model is in use: weights and
 * token text are read from it in place.  Everything else the model
 * needs is taken from arena.  max_seq_len, when non-zero, caps the
 * context length and with it the size of the key/value cache.
 *
 * Returns LL_OK or an LL_E_* code; m->err_name then names the
 * offending key or tensor where there is one.
 */
static inline int ll_open(struct ll_model *m, const void *image, size_t size,
			  struct ll_arena *arena, uint32_t max_seq_len)
{
	struct gguf_kv *kvs;
	struct gguf_tensor *tensors;
	uint32_t n_kv, n_tensors;
	int err;

	m->arena = arena;
	m->stop = LL_STOP_NONE;
	m->gguf_err = GGUF_OK;
	m->err_name[0] = '\0';
	m->eot_id = -1;

	err = gguf_peek_counts(image, size, &n_kv, &n_tensors);
	if (err != GGUF_OK) {
		m->gguf_err = err;
		return LL_E_GGUF;
	}
	kvs = (struct gguf_kv *) ll_alloc(arena, n_kv, sizeof(*kvs));
	tensors = (struct gguf_tensor *) ll_alloc(arena, n_tensors,
						  sizeof(*tensors));
	if (kvs == NULL || tensors == NULL)
		return LL_E_NOMEM;
	err = gguf_open(&m->gguf, image, size, kvs, n_kv, tensors, n_tensors);
	if (err != GGUF_OK) {
		m->gguf_err = err;
		return LL_E_GGUF;
	}

	err = ll_load_config(m, max_seq_len);
	if (err == LL_OK)
		err = ll_load_vocab(m);
	if (err == LL_OK)
		err = ll_load_weights(m);
	if (err == LL_OK)
		err = ll_alloc_state(m);
	return err;
}

/*
 * Run the transformer for one token at position pos.  Positions must
 * be fed in order from 0, since each call extends the key/value cache.
 *
 * Returns the logits [vocab_size], or NULL when token or pos is out
 * of range.
 */
static inline double *ll_forward(struct ll_model *m, int32_t token,
				 uint32_t pos)
{
	const struct ll_config *c = &m->cfg;
	const struct ll_weights *w = &m->w;
	struct ll_state *s = &m->s;
	const struct ll_layer *ly;
	double *kc, *vc;
	uint32_t l;

	if (token < 0 || (uint32_t) token >= c->vocab_size || pos >= c->seq_len)
		return NULL;

	/* x = token_embedding[token] */
	if (lt_dequant_row(&w->token_embedding, (uint32_t) token, s->x) != 0)
		return NULL;

	for (l = 0; l < c->n_layers; l++) {
		ly = &w->layers[l];
		kc = s->k_cache + (size_t) l * c->seq_len * c->kv_dim;
		vc = s->v_cache + (size_t) l * c->seq_len * c->kv_dim;

		/* Attention: x += wo @ mha(rope(wq @ n, wk @ n), wv @ n) */
		lt_rmsnorm(s->xb, s->x, ly->attn_norm, c->dim, c->norm_eps);
		(void) lt_matvec(&ly->wq, s->q, s->xb);
		(void) lt_matvec(&ly->wk, s->k, s->xb);
		(void) lt_matvec(&ly->wv, s->v, s->xb);
		lt_rope(s->q, s->k, (int32_t) pos, c->n_heads, c->n_kv_heads,
			c->head_dim, c->rope_theta, c->rope_freq_scale);
		lt_copy(kc + (size_t) pos * c->kv_dim, s->k, c->kv_dim);
		lt_copy(vc + (size_t) pos * c->kv_dim, s->v, c->kv_dim);
		lt_mha(s->xb, s->q, kc, vc, s->att, c->n_heads, c->n_kv_heads,
		       c->head_dim, pos, c->kv_dim);
		(void) lt_matvec(&ly->wo, s->xb2, s->xb);
		lt_accum(s->x, s->xb2, c->dim);

		/* SwiGLU: x += wdown @ (silu(wgate @ n) * (wup @ n)) */
		lt_rmsnorm(s->xb, s->x, ly->ffn_norm, c->dim, c->norm_eps);
		(void) lt_matvec(&ly->wgate, s->hb, s->xb);
		(void) lt_matvec(&ly->wup, s->hb2, s->xb);
		lt_silu(s->hb, c->hidden_dim);
		lt_elmul(s->hb, s->hb2, c->hidden_dim);
		(void) lt_matvec(&ly->wdown, s->xb, s->hb);
		lt_accum(s->x, s->xb, c->dim);
	}

	lt_rmsnorm(s->x, s->x, w->output_norm, c->dim, c->norm_eps);
	(void) lt_matvec(&w->output, s->logits, s->x);
	return s->logits;
}

/*
 * Feed the prompt tokens, then sample until an end token, max_tokens
 * (0 = no limit), the end of the context window, or a stop request
 * from emit.  emit may be NULL.
 *
 * Returns the number of tokens generated, or an LL_E_* code.
 * m->stop records why generation ended.
 */
static inline int32_t ll_generate_tokens(struct ll_model *m,
					 struct ls_state *samp,
					 const int32_t *prompt,
					 uint32_t n_prompt, uint32_t max_tokens,
					 ll_emit_fn emit, void *arg)
{
	const struct ll_config *c = &m->cfg;
	double *logits;
	int32_t token, next, len;
	uint32_t pos, gen = 0;

	m->stop = LL_STOP_NONE;
	if (n_prompt == 0)
		return 0;

	token = prompt[0];
	for (pos = 0;; pos++) {
		if (pos >= c->seq_len) {
			m->stop = LL_STOP_CONTEXT;
			break;
		}
		logits = ll_forward(m, token, pos);
		if (logits == NULL)
			return LL_E_TOKEN;
		if (pos + 1 < n_prompt) {
			token = prompt[pos + 1];
			continue;
		}

		next = ls_sample(samp, logits, c->vocab_size);
		if (next < 0)
			return LL_E_SAMPLE;
		if (next == m->vocab.eos_id || next == m->eot_id) {
			m->stop = LL_STOP_EOS;
			break;
		}
		gen++;
		if (emit != NULL) {
			len = ltk_decode_token(&m->vocab, next, m->piece,
					       m->piece_cap);
			if (len < 0)
				len = 0;
			if (emit(arg, next, m->piece, (uint32_t) len) != 0) {
				m->stop = LL_STOP_CALLBACK;
				break;
			}
		}
		if (max_tokens != 0 && gen >= max_tokens) {
			m->stop = LL_STOP_LENGTH;
			break;
		}
		token = next;
	}
	return (int32_t) gen;
}

/* Tokenise prompt[n] with BOS, then generate.  Scratch memory comes
   from the arena and is released before returning. */
static inline int32_t ll_stream_ex(struct ll_model *m, struct ls_state *samp,
				   const char *prompt, uint32_t n,
				   int parse_special, uint32_t max_tokens,
				   ll_emit_fn emit, void *arg)
{
	struct ll_arena *a = m->arena;
	size_t mark = a->used;
	struct ltk_work work;
	int32_t *ids;
	int32_t cnt, ret;

	if (n > (1u << 28))
		return LL_E_NOMEM;
	ids = (int32_t *) ll_alloc(a, LTK_MAX_IDS(n), sizeof(*ids));
	work.text_cap = LTK_WORK_TEXT(n);
	work.text = (char *) ll_alloc(a, work.text_cap, 1);
	work.slot_cap = LTK_WORK_SLOTS(n);
	work.slots = (struct ltk_slot *) ll_alloc(a, work.slot_cap,
						  sizeof(*work.slots));
	if (ids == NULL || work.text == NULL || work.slots == NULL) {
		a->used = mark;
		return LL_E_NOMEM;
	}

	cnt = ltk_encode_ex(&m->vocab, prompt, n, 1, 0, parse_special, ids,
			    LTK_MAX_IDS(n), &work);
	if (cnt < 0)
		ret = LL_E_NOMEM;
	else
		ret = ll_generate_tokens(m, samp, ids, (uint32_t) cnt,
					 max_tokens, emit, arg);
	a->used = mark;
	return ret;
}

/*
 * Streaming generation: emit is called with each token as it is
 * produced.  Returns the number of tokens generated or an LL_E_* code.
 */
static inline int32_t ll_stream(struct ll_model *m, struct ls_state *samp,
				const char *prompt, uint32_t n,
				uint32_t max_tokens, ll_emit_fn emit, void *arg)
{
	return ll_stream_ex(m, samp, prompt, n, 0, max_tokens, emit, arg);
}

/* Collects generated text into a caller's buffer. */
struct ll_textbuf {
	char *out;
	uint32_t cap;
	uint32_t len;
	int overflow;
};

static inline int ll_emit_text(void *arg, int32_t token, const char *piece,
			       uint32_t len)
{
	struct ll_textbuf *tb = (struct ll_textbuf *) arg;
	uint32_t i;

	(void) token;
	if (len >= tb->cap - tb->len) {
		tb->overflow = 1;
		return 1;
	}
	for (i = 0; i < len; i++)
		tb->out[tb->len + i] = piece[i];
	tb->len += len;
	return 0;
}

static inline int32_t ll_generate_ex(struct ll_model *m, struct ls_state *samp,
				     const char *prompt, uint32_t n,
				     int parse_special, uint32_t max_tokens,
				     char *out, uint32_t out_cap)
{
	struct ll_textbuf tb;
	int32_t ret;

	if (out_cap == 0)
		return LL_E_SPACE;
	tb.out = out;
	tb.cap = out_cap;
	tb.len = 0;
	tb.overflow = 0;
	ret = ll_stream_ex(m, samp, prompt, n, parse_special, max_tokens,
			   ll_emit_text, &tb);
	out[tb.len] = '\0';
	if (ret >= 0 && tb.overflow)
		return LL_E_SPACE;
	return ret;
}

/*
 * Generate text for prompt[n] into out[out_cap], NUL-terminated and
 * not including the prompt.  Returns the number of tokens generated or
 * an LL_E_* code; on LL_E_SPACE out holds the text that fitted.
 */
static inline int32_t ll_generate(struct ll_model *m, struct ls_state *samp,
				  const char *prompt, uint32_t n,
				  uint32_t max_tokens, char *out,
				  uint32_t out_cap)
{
	return ll_generate_ex(m, samp, prompt, n, 0, max_tokens, out, out_cap);
}

/* LLaMA 3 chat template pieces. */
#define LL_CHAT_SYSTEM	"<|start_header_id|>system<|end_header_id|>\n\n"
#define LL_CHAT_USER	"<|start_header_id|>user<|end_header_id|>\n\n"
#define LL_CHAT_ASSIST	"<|start_header_id|>assistant<|end_header_id|>\n\n"
#define LL_CHAT_EOT	"<|eot_id|>"

/* Bytes ll_chat_prompt needs for the given strings, including the NUL. */
static inline uint32_t ll_chat_prompt_size(const char *system, const char *user)
{
	uint32_t n = (uint32_t) (sizeof(LL_CHAT_USER) - 1 + sizeof(LL_CHAT_EOT) - 1
				 + sizeof(LL_CHAT_ASSIST) - 1 + 1)
		     + ll_strlen(user);

	if (system != NULL && system[0] != '\0')
		n += (uint32_t) (sizeof(LL_CHAT_SYSTEM) - 1
				 + sizeof(LL_CHAT_EOT) - 1)
		     + ll_strlen(system);
	return n;
}

static inline uint32_t ll_append(char *out, uint32_t pos, const char *z)
{
	while (*z != '\0')
		out[pos++] = *z++;
	return pos;
}

/*
 * Wrap a system and a user message in the LLaMA 3 chat template,
 * ending with the assistant header so that the model answers next.
 * system may be NULL or empty.  Returns the prompt length, or -1 when
 * cap is below ll_chat_prompt_size.
 */
static inline int32_t ll_chat_prompt(const char *system, const char *user,
				     char *out, uint32_t cap)
{
	uint32_t n = 0;

	if (cap < ll_chat_prompt_size(system, user))
		return -1;
	if (system != NULL && system[0] != '\0') {
		n = ll_append(out, n, LL_CHAT_SYSTEM);
		n = ll_append(out, n, system);
		n = ll_append(out, n, LL_CHAT_EOT);
	}
	n = ll_append(out, n, LL_CHAT_USER);
	n = ll_append(out, n, user);
	n = ll_append(out, n, LL_CHAT_EOT);
	n = ll_append(out, n, LL_CHAT_ASSIST);
	out[n] = '\0';
	return (int32_t) n;
}

/*
 * Answer a user message, with an optional system message, using the
 * LLaMA 3 chat template.  Output and return value are as for
 * ll_generate.
 */
static inline int32_t ll_chat(struct ll_model *m, struct ls_state *samp,
			      const char *system, const char *user,
			      uint32_t max_tokens, char *out, uint32_t out_cap)
{
	struct ll_arena *a = m->arena;
	size_t mark = a->used;
	uint32_t cap = ll_chat_prompt_size(system, user);
	char *prompt = (char *) ll_alloc(a, cap, 1);
	int32_t n, ret;

	if (prompt == NULL)
		return LL_E_NOMEM;
	n = ll_chat_prompt(system, user, prompt, cap);
	ret = ll_generate_ex(m, samp, prompt, (uint32_t) n, 1, max_tokens, out,
			     out_cap);
	a->used = mark;
	return ret;
}

#endif /* _LLAMA_LLAMA_H_ */
