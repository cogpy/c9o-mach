/*
 * LLaMA Model Test
 * Builds a small synthetic LLaMA model in memory, loads it through the
 * GGUF parser and runs it on bare Mach: tokenization, the transformer
 * forward pass, sampling, text generation, the chat template, and
 * token streaming over a Mach port.  Results are compared with an
 * independent numpy computation.  See docs/llama-inference.md and
 * tests/include/llama.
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

#ifndef LLAMA_HOST_TEST
#include <mach/message.h>
#endif

#include <llama/hosted.h>

#ifndef LLAMA_HOST_TEST
#include <mach.user.h>
#include <mach_port.user.h>
#endif

#include <llama/llama.h>
#include <llama/fixture.h>
#include <llama/expect.h>

/* The reference runs in numpy; the port may run on x87 with extended
   intermediates.  Agreement is to rounding, far inside this bound. */
#define TOL		1.0e-9

#define IMAGE_MAX	(64 * 1024)
#define ARENA_BYTES	(256 * 1024)
#define TEXT_MAX	256

static uint8_t image[IMAGE_MAX];	/* main model, kept loaded */
static uint8_t image2[IMAGE_MAX];	/* variants and corrupted copies */
static double arena_mem[ARENA_BYTES / sizeof(double)];
static double arena2_mem[ARENA_BYTES / sizeof(double)];

static size_t image_size;
static struct ll_arena arena;
static struct ll_arena arena2;
static struct ll_model model;
static struct ll_model model2;

static int bytes_eq(const char *a, const char *b, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		if (a[i] != b[i])
			return 0;
	return 1;
}

static int ids_eq(const int32_t *a, const int32_t *b, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		if (a[i] != b[i])
			return 0;
	return 1;
}

/* Build a variant into image2 and load it into model2. */
static size_t load_variant(unsigned flags, uint32_t want_size,
			   uint32_t want_sum)
{
	size_t n = fx_build_model(image2, sizeof(image2), flags);
	int err;

	ASSERT(n == want_size, "variant image size");
	ASSERT(fx_checksum(image2, n) == want_sum, "variant image checksum");
	ll_arena_init(&arena2, arena2_mem, sizeof(arena2_mem));
	err = ll_open(&model2, image2, n, &arena2, 0);
	if (err != LL_OK)
		printf("llama: variant %u: %s (%s)\n", flags, ll_strerror(err),
		       model2.err_name);
	ASSERT(err == LL_OK, "variant loads");
	return n;
}

static void check_logits(const struct ll_model *m, const double *lg,
			 const struct fxe_logits *e, const char *what)
{
	uint32_t n = m->cfg.vocab_size;
	uint32_t am = ls_argmax(lg, n);
	double sum = 0.0;
	uint32_t i;

	for (i = 0; i < n; i++)
		sum += lg[i];
	if ((int32_t) am != e->argmax || !ll_test_near(lg[am], e->max, TOL)
	    || !ll_test_near(sum, e->sum, TOL))
		printf("llama: %s: argmax %u (want %d), max %ld (want %ld), "
		       "sum %ld (want %ld) micro\n", what, am, e->argmax,
		       ll_test_micro(lg[am]), ll_test_micro(e->max),
		       ll_test_micro(sum), ll_test_micro(e->sum));
	ASSERT((int32_t) am == e->argmax, what);
	ASSERT(ll_test_near(lg[am], e->max, TOL), what);
	ASSERT(ll_test_near(sum, e->sum, TOL), what);
	for (i = 0; i < 4; i++)
		ASSERT(ll_test_near(lg[fxe_probe_ids[i]], e->probe[i], TOL), what);
}

/* Feed the reference prompt ids and return the last logits. */
static double *feed_prompt(struct ll_model *m)
{
	double *lg = NULL;
	uint32_t pos;

	for (pos = 0; pos < FXE_N_PROMPT; pos++) {
		lg = ll_forward(m, fxe_prompt_ids[pos], pos);
		ASSERT(lg != NULL, "forward");
	}
	return lg;
}

/* Leg 1: the image is the one the reference was computed from. */
static void test_image_leg(void)
{
	int err;

	image_size = fx_build_model(image, sizeof(image), 0);
	ASSERT(image_size == FXE_MAIN_SIZE, "image size");
	ASSERT(fx_checksum(image, image_size) == FXE_MAIN_SUM, "image checksum");
	ASSERT(fx_build_model(image2, 1000, 0) == 0, "short buffer rejected");

	ll_arena_init(&arena, arena_mem, sizeof(arena_mem));
	err = ll_open(&model, image, image_size, &arena, 0);
	if (err != LL_OK)
		printf("llama: open: %s (%s)\n", ll_strerror(err), model.err_name);
	ASSERT(err == LL_OK, "model loads");

	printf("llama: %u-byte GGUF image built and loaded, %u bytes of arena\n",
	       (unsigned) image_size, (unsigned) arena.used);
}

/* Leg 2: what the loader read from the metadata. */
static void test_config_leg(void)
{
	const struct ll_config *c = &model.cfg;
	const struct ltk_vocab *v = &model.vocab;
	const struct gguf_tensor *t;

	ASSERT(model.gguf.version == 3, "gguf version");
	ASSERT(model.gguf.alignment == 32, "default alignment");
	ASSERT((model.gguf.data_offset & 31) == 0, "data section aligned");
	ASSERT(gguf_str_eq(gguf_get_str(&model.gguf, "general.architecture"),
			   "llama"), "architecture");

	ASSERT(c->dim == FX_DIM && c->hidden_dim == FX_HIDDEN, "dims");
	ASSERT(c->n_layers == FX_LAYERS, "layers");
	ASSERT(c->n_heads == FX_HEADS && c->n_kv_heads == FX_KV_HEADS, "heads");
	ASSERT(c->head_dim == FX_HEAD_DIM && c->kv_dim == FX_KV_DIM
	       && c->kv_mul == 2, "derived dims");
	ASSERT(c->seq_len == FX_SEQ, "context length");
	ASSERT(c->vocab_size == FXE_VOCAB && FX_VOCAB == FXE_VOCAB, "vocab size");
	ASSERT(c->rope_theta == 10000.0 && c->rope_freq_scale == 1.0, "rope");
	ASSERT(c->norm_eps == (double) 1.0e-5f, "norm epsilon");

	ASSERT(v->bos_id == FX_TOK_BOS && v->eos_id == FX_TOK_EOS
	       && v->unk_id == FX_TOK_UNK && v->pad_id == -1, "special ids");
	ASSERT(model.eot_id == FX_TOK_EOT, "end-of-turn id found by name");
	ASSERT(v->escape_spaces && v->add_space_prefix, "sentencepiece flags");
	ASSERT(v->types != NULL && v->types[FX_TOK_BOS] == LTK_CONTROL
	       && v->types[FX_TOK_BYTE0] == LTK_BYTE, "token types");
	ASSERT(v->byte_id[0x41] == FX_TOK_BYTE0 + 0x41, "byte token map");
	ASSERT(ltk_find(v, "assistant", 9) == (int32_t) FX_VOCAB - 1,
	       "last piece");

	/* Weights are used where they lie in the image, in their stored
	   types. */
	t = gguf_find_tensor(&model.gguf, "blk.1.ffn_gate.weight");
	ASSERT(t != NULL && t->dtype == LT_Q5_1 && t->ne[0] == FX_DIM
	       && t->ne[1] == FX_HIDDEN, "tensor descriptor");
	ASSERT(model.w.layers[1].wgate.data == gguf_tensor_data(&model.gguf, t),
	       "weights are not copied");
	ASSERT(model.w.layers[1].wgate.dtype == LT_Q5_1, "weight type kept");
	ASSERT(model.w.token_embedding.dtype == LT_Q8_0, "embedding type");
	ASSERT(model.w.output.data != model.w.token_embedding.data,
	       "separate output layer");

	printf("llama: config dim=%u layers=%u heads=%u/%u ffn=%u ctx=%u "
	       "vocab=%u\n", c->dim, c->n_layers, c->n_heads, c->n_kv_heads,
	       c->hidden_dim, c->seq_len, c->vocab_size);
}

/* Leg 3: tokenizer against the reference's llama.cpp-style encoder. */
static void test_tokenizer_leg(void)
{
	const struct ltk_vocab *v = &model.vocab;
	static int32_t ids[LTK_MAX_IDS(TEXT_MAX)];
	static char wtext[LTK_WORK_TEXT(TEXT_MAX)];
	static struct ltk_slot wslots[LTK_WORK_SLOTS(TEXT_MAX)];
	static char text[4 * TEXT_MAX];
	struct ltk_work work;
	const struct fxe_tok *e;
	uint32_t i, j, n, len, dlen;
	int32_t cnt, k;

	work.text = wtext;
	work.text_cap = sizeof(wtext);
	work.slots = wslots;
	work.slot_cap = LTK_WORK_SLOTS(TEXT_MAX);

	for (i = 0; i < sizeof(fxe_toks) / sizeof(fxe_toks[0]); i++) {
		e = &fxe_toks[i];
		n = ll_strlen(e->text);
		ASSERT(n <= TEXT_MAX, "vector fits");

		cnt = ltk_encode_ex(v, e->text, n, 1, 0, e->parse_special, ids,
				    LTK_MAX_IDS(TEXT_MAX), &work);
		if (cnt != (int32_t) e->n || !ids_eq(ids, e->ids, e->n)) {
			printf("llama: vector %u: got %d ids:", i, cnt);
			for (j = 0; cnt > 0 && j < (uint32_t) cnt; j++)
				printf(" %d", ids[j]);
			printf("\n");
		}
		ASSERT(cnt == (int32_t) e->n, "token count");
		ASSERT(ids_eq(ids, e->ids, e->n), "token ids");

		/* Token by token, the ids spell the reference's decoding. */
		len = 0;
		for (j = 0; j < e->n; j++) {
			k = ltk_decode_token(v, ids[j], text + len,
					     (uint32_t) sizeof(text) - len);
			ASSERT(k >= 0, "decode token");
			len += (uint32_t) k;
		}
		dlen = ll_strlen(e->decoded);
		ASSERT(len == dlen && bytes_eq(text, e->decoded, len),
		       "decoded pieces");

		/* Without BOS or special parsing, decoding inverts encoding. */
		if (!e->parse_special) {
			cnt = ltk_encode(v, e->text, n, 0, 0, ids,
					 LTK_MAX_IDS(TEXT_MAX), &work);
			ASSERT(cnt >= 0, "encode without bos");
			k = ltk_decode(v, ids, (uint32_t) cnt, text, sizeof(text));
			ASSERT(k == (int32_t) n && bytes_eq(text, e->text, n),
			       "round trip");
		}
	}

	/* An output array one entry short is reported, not overrun. */
	n = ll_strlen(FXE_PROMPT);
	ASSERT(ltk_encode(v, FXE_PROMPT, n, 1, 0, ids, FXE_N_PROMPT - 1, &work)
	       == -1, "id overflow detected");
	work.slot_cap = 3;
	ASSERT(ltk_encode(v, FXE_PROMPT, n, 1, 0, ids, LTK_MAX_IDS(TEXT_MAX),
			  &work) == -1, "slot overflow detected");

	printf("llama: %u tokenizer vectors match the reference\n",
	       (unsigned) (sizeof(fxe_toks) / sizeof(fxe_toks[0])));
}

/* Leg 4: forward pass, position by position. */
static void test_forward_leg(void)
{
	double *lg;
	uint32_t pos;

	for (pos = 0; pos < FXE_N_PROMPT; pos++) {
		lg = ll_forward(&model, fxe_prompt_ids[pos], pos);
		ASSERT(lg != NULL, "forward");
		check_logits(&model, lg, &fxe_logits[pos], "logits");
	}

	/* Re-running a position from the same cache gives the same bits. */
	lg = ll_forward(&model, fxe_prompt_ids[FXE_N_PROMPT - 1],
			FXE_N_PROMPT - 1);
	check_logits(&model, lg, &fxe_logits[FXE_N_PROMPT - 1], "repeat logits");

	ASSERT(ll_forward(&model, -1, 0) == NULL, "negative token rejected");
	ASSERT(ll_forward(&model, FXE_VOCAB, 0) == NULL, "token past vocabulary");
	ASSERT(ll_forward(&model, 1, FX_SEQ) == NULL, "position past context");

	printf("llama: logits match the numpy reference at %u positions\n",
	       FXE_N_PROMPT);
}

/* Collects generated ids and text. */
struct capture {
	int32_t ids[FX_SEQ + 1];
	char text[TEXT_MAX];
	uint32_t n;
	uint32_t len;
	uint32_t stop_after;	/* 0 = never */
};

static int capture_emit(void *arg, int32_t token, const char *piece,
			uint32_t len)
{
	struct capture *c = (struct capture *) arg;
	uint32_t i;

	ASSERT(c->n < FX_SEQ + 1 && c->len + len <= TEXT_MAX, "capture room");
	c->ids[c->n++] = token;
	for (i = 0; i < len; i++)
		c->text[c->len++] = piece[i];
	return c->stop_after != 0 && c->n >= c->stop_after;
}

static void run_stream(struct ll_model *m, const struct ls_config *cfg,
		       struct capture *c, const int32_t *want, uint32_t want_n,
		       const char *want_text, uint32_t want_len, const char *what)
{
	static uint32_t idx[FXE_VOCAB];
	struct ls_state samp;
	int32_t n;
	uint32_t i;

	ls_init(&samp, cfg, idx, FXE_VOCAB);
	c->n = 0;
	c->len = 0;
	c->stop_after = 0;
	n = ll_stream(m, &samp, FXE_PROMPT, ll_strlen(FXE_PROMPT), FXE_N_GEN,
		      capture_emit, c);
	if (n != (int32_t) want_n || !ids_eq(c->ids, want, want_n)) {
		printf("llama: %s: got %d tokens:", what, n);
		for (i = 0; i < c->n; i++)
			printf(" %d", c->ids[i]);
		printf("\n");
	}
	ASSERT(n == (int32_t) want_n && c->n == want_n, what);
	ASSERT(ids_eq(c->ids, want, want_n), what);
	ASSERT(c->len == want_len && bytes_eq(c->text, want_text, want_len), what);
	ASSERT(m->stop == (want_n == FXE_N_GEN ? LL_STOP_LENGTH : LL_STOP_EOS),
	       what);
}

/* Leg 5: generation under each sampling strategy. */
static void test_generate_leg(void)
{
	static uint32_t idx[FXE_VOCAB];
	static char out[TEXT_MAX];
	struct ls_config cfg;
	struct ls_state samp;
	struct capture c;
	uint32_t mark;
	int32_t n;

	/* Greedy, through the text interface. */
	ls_default_config(&cfg);
	cfg.temperature = 0.0;
	ls_init(&samp, &cfg, idx, FXE_VOCAB);
	mark = (uint32_t) arena.used;
	n = ll_generate(&model, &samp, FXE_PROMPT, ll_strlen(FXE_PROMPT),
			FXE_N_GEN, out, sizeof(out));
	ASSERT(n == FXE_N_GREEDY, "greedy token count");
	ASSERT(ll_strlen(out) == sizeof(FXE_GREEDY_TEXT) - 1
	       && bytes_eq(out, FXE_GREEDY_TEXT, sizeof(FXE_GREEDY_TEXT) - 1),
	       "greedy text");
	ASSERT(arena.used == mark, "generation scratch released");
	run_stream(&model, &cfg, &c, fxe_greedy, FXE_N_GREEDY, FXE_GREEDY_TEXT,
		   sizeof(FXE_GREEDY_TEXT) - 1, "greedy stream");

	/* Default configuration: temperature, top-k, min-p, top-p. */
	ls_default_config(&cfg);
	run_stream(&model, &cfg, &c, fxe_sampled, FXE_N_SAMPLED, FXE_SAMPLED_TEXT,
		   sizeof(FXE_SAMPLED_TEXT) - 1, "default sampler");

	/* Temperature alone: a categorical draw over the vocabulary. */
	cfg.temperature = 1.3;
	cfg.top_k = 0;
	cfg.top_p = 1.0;
	cfg.min_p = 0.0;
	cfg.seed = 7;
	run_stream(&model, &cfg, &c, fxe_plain, FXE_N_PLAIN, FXE_PLAIN_TEXT,
		   sizeof(FXE_PLAIN_TEXT) - 1, "categorical sampler");

	ls_default_config(&cfg);
	cfg.mirostat = 1;
	run_stream(&model, &cfg, &c, fxe_mirostat1, FXE_N_MIROSTAT1,
		   FXE_MIROSTAT1_TEXT, sizeof(FXE_MIROSTAT1_TEXT) - 1,
		   "mirostat v1");
	cfg.mirostat = 2;
	run_stream(&model, &cfg, &c, fxe_mirostat2, FXE_N_MIROSTAT2,
		   FXE_MIROSTAT2_TEXT, sizeof(FXE_MIROSTAT2_TEXT) - 1,
		   "mirostat v2");

	/* Mirostat's surprise bound ends where the reference's does. */
	cfg.mirostat = 1;
	ls_init(&samp, &cfg, idx, FXE_VOCAB);
	n = ll_stream(&model, &samp, FXE_PROMPT, ll_strlen(FXE_PROMPT),
		      FXE_N_GEN, NULL, NULL);
	ASSERT(n == FXE_N_MIROSTAT1, "mirostat v1 without callback");
	ASSERT(ll_test_near(samp.mu, FXE_MIROSTAT1_MU, TOL), "mirostat v1 mu");
	cfg.mirostat = 2;
	ls_init(&samp, &cfg, idx, FXE_VOCAB);
	n = ll_stream(&model, &samp, FXE_PROMPT, ll_strlen(FXE_PROMPT),
		      FXE_N_GEN, NULL, NULL);
	ASSERT(n == FXE_N_MIROSTAT2, "mirostat v2 without callback");
	ASSERT(ll_test_near(samp.mu, FXE_MIROSTAT2_MU, TOL), "mirostat v2 mu");

	/* A callback can stop generation. */
	ls_default_config(&cfg);
	cfg.temperature = 0.0;
	ls_init(&samp, &cfg, idx, FXE_VOCAB);
	c.n = 0;
	c.len = 0;
	c.stop_after = 3;
	n = ll_stream(&model, &samp, FXE_PROMPT, ll_strlen(FXE_PROMPT), 0,
		      capture_emit, &c);
	ASSERT(n == 3 && model.stop == LL_STOP_CALLBACK, "callback stop");
	ASSERT(ids_eq(c.ids, fxe_greedy, 3), "callback saw the first tokens");

	/* With no token limit, generation ends at an end token or when
	   the context window is full. */
	ls_init(&samp, &cfg, idx, FXE_VOCAB);
	n = ll_stream(&model, &samp, FXE_PROMPT, ll_strlen(FXE_PROMPT), 0,
		      NULL, NULL);
	ASSERT(n >= FXE_N_GREEDY && n <= FX_SEQ - FXE_N_PROMPT + 1,
	       "unbounded generation is bounded by the context");
	ASSERT(model.stop == LL_STOP_CONTEXT || model.stop == LL_STOP_EOS,
	       "context stop");

	/* An output buffer too small for the text is reported. */
	ls_init(&samp, &cfg, idx, FXE_VOCAB);
	n = ll_generate(&model, &samp, FXE_PROMPT, ll_strlen(FXE_PROMPT),
			FXE_N_GEN, out, 4);
	ASSERT(n == LL_E_SPACE && ll_strlen(out) < 4, "small output buffer");

	/* A sampler whose scratch is smaller than the vocabulary fails
	   cleanly on the strategies that rank tokens. */
	ls_default_config(&cfg);
	ls_init(&samp, &cfg, idx, FXE_VOCAB - 1);
	n = ll_stream(&model, &samp, FXE_PROMPT, ll_strlen(FXE_PROMPT),
		      FXE_N_GEN, NULL, NULL);
	ASSERT(n == LL_E_SAMPLE, "sampler scratch too small");

	printf("llama: greedy, top-k/min-p/top-p, categorical and mirostat "
	       "v1/v2 generation match\n");
}

/* Leg 6: the chat template. */
static void test_chat_leg(void)
{
	static uint32_t idx[FXE_VOCAB];
	static char prompt[TEXT_MAX];
	static char out[TEXT_MAX];
	const struct fxe_tok *e =
		&fxe_toks[sizeof(fxe_toks) / sizeof(fxe_toks[0]) - 1];
	struct ls_config cfg;
	struct ls_state samp;
	int32_t n;

	/* The templated prompt is the text the reference tokenised. */
	n = ll_chat_prompt("the cat", "hello world", prompt, sizeof(prompt));
	ASSERT(n == (int32_t) ll_strlen(e->text)
	       && bytes_eq(prompt, e->text, (uint32_t) n), "chat template");
	ASSERT(ll_chat_prompt_size("the cat", "hello world") == (uint32_t) n + 1,
	       "chat prompt size");
	ASSERT(ll_chat_prompt("the cat", "hello world", prompt, (uint32_t) n)
	       == -1, "chat prompt overflow detected");

	/* Without a system message the system turn is left out. */
	n = ll_chat_prompt(NULL, "hi", prompt, sizeof(prompt));
	ASSERT(n == (int32_t) (sizeof(LL_CHAT_USER "hi" LL_CHAT_EOT
				      LL_CHAT_ASSIST) - 1)
	       && bytes_eq(prompt, LL_CHAT_USER "hi" LL_CHAT_EOT LL_CHAT_ASSIST,
			   (uint32_t) n), "chat template without system");
	ASSERT(ll_chat_prompt("", "hi", out, sizeof(out)) == n
	       && bytes_eq(out, prompt, (uint32_t) n), "empty system message");

	ls_default_config(&cfg);
	cfg.temperature = 0.0;
	ls_init(&samp, &cfg, idx, FXE_VOCAB);
	n = ll_chat(&model, &samp, "the cat", "hello world", FXE_N_GEN, out,
		    sizeof(out));
	ASSERT(n == FXE_N_CHAT, "chat reply length");
	ASSERT(ll_strlen(out) == sizeof(FXE_CHAT_TEXT) - 1
	       && bytes_eq(out, FXE_CHAT_TEXT, sizeof(FXE_CHAT_TEXT) - 1),
	       "chat reply text");

	/* The templated prompt nearly fills the context, so the reply ends
	   where the window does, short of the token limit. */
	ASSERT(e->n + FXE_N_CHAT == FX_SEQ + 1 && FXE_N_CHAT < FXE_N_GEN,
	       "reply fills the context");
	ASSERT(model.stop == LL_STOP_CONTEXT, "chat stop reason");

	printf("llama: chat template tokenised with control tokens, reply of "
	       "%d tokens matches\n", n);
}

/* Leg 7: the other model layouts. */
static void test_variants_leg(void)
{
	static uint32_t idx[FXE_VOCAB];
	static char out[TEXT_MAX];
	struct ls_config cfg;
	struct ls_state samp;
	char piece[16];
	size_t n;
	int32_t k;

	ls_default_config(&cfg);
	cfg.temperature = 0.0;

	/* Output layer tied to the embedding table. */
	load_variant(FX_TIED, FXE_TIED_SIZE, FXE_TIED_SUM);
	ASSERT(model2.w.output.data == model2.w.token_embedding.data
	       && model2.w.output.dtype == LT_Q8_0, "tied output shares weights");
	check_logits(&model2, feed_prompt(&model2), &fxe_logits_tied,
		     "tied logits");
	ls_init(&samp, &cfg, idx, FXE_VOCAB);
	k = ll_generate(&model2, &samp, FXE_PROMPT, ll_strlen(FXE_PROMPT),
			FXE_N_GEN, out, sizeof(out));
	ASSERT(k == FXE_N_TIED
	       && ll_strlen(out) == sizeof(FXE_TIED_TEXT) - 1
	       && bytes_eq(out, FXE_TIED_TEXT, sizeof(FXE_TIED_TEXT) - 1),
	       "tied generation");

	/* A non-default general.alignment moves the data section. */
	n = load_variant(FX_ALIGN64, FXE_ALIGN64_SIZE, FXE_ALIGN64_SUM);
	ASSERT(model2.gguf.alignment == 64
	       && (model2.gguf.data_offset & 63) == 0, "alignment honoured");
	ASSERT(n != image_size, "alignment changes the layout");
	check_logits(&model2, feed_prompt(&model2), &fxe_logits_align64,
		     "aligned logits");

	/* No tokenizer metadata: tokens are the decimal numbers. */
	load_variant(FX_NO_VOCAB, FXE_NOVOCAB_SIZE, FXE_NOVOCAB_SUM);
	ASSERT(model2.cfg.vocab_size == FXE_VOCAB, "vocab size from metadata");
	ASSERT(model2.vocab.types == NULL && !model2.vocab.escape_spaces,
	       "plain vocabulary");
	ASSERT(ltk_decode_token(&model2.vocab, 123, piece, sizeof(piece)) == 3
	       && bytes_eq(piece, "123", 3), "integer token text");
	ASSERT(ltk_find(&model2.vocab, "339", 3) == 339, "integer token lookup");
	ASSERT(model2.vocab.scores[7] == -7.0, "default scores");
	check_logits(&model2, feed_prompt(&model2), &fxe_logits_novocab,
		     "no-vocabulary logits");

	/* A context cap shrinks the key/value cache. */
	ll_arena_init(&arena2, arena2_mem, sizeof(arena2_mem));
	ASSERT(ll_open(&model2, image, image_size, &arena2, 8) == LL_OK,
	       "open with context cap");
	ASSERT(model2.cfg.seq_len == 8, "context capped");
	ASSERT(ll_forward(&model2, 1, 8) == NULL, "cap enforced");
	check_logits(&model2, feed_prompt(&model2),
		     &fxe_logits[FXE_N_PROMPT - 1], "capped logits");

	printf("llama: tied-output, 64-byte-aligned, vocabulary-less and "
	       "context-capped variants match\n");
}

/* Offset of the first occurrence of z in buf, or n when absent. */
static size_t find_bytes(const uint8_t *buf, size_t n, const char *z)
{
	uint32_t len = ll_strlen(z);
	size_t i;

	for (i = 0; i + len <= n; i++)
		if (bytes_eq((const char *) buf + i, z, len))
			return i;
	return n;
}

static void copy_image(void)
{
	size_t i;

	for (i = 0; i < image_size; i++)
		image2[i] = image[i];
}

static int open_copy(size_t size, size_t arena_bytes)
{
	ll_arena_init(&arena2, arena2_mem, arena_bytes);
	return ll_open(&model2, image2, size, &arena2, 0);
}

/* Leg 8: malformed input is refused, never trusted. */
static void test_errors_leg(void)
{
	size_t off, n;
	uint32_t count = 0;
	int err;

	/* Every proper prefix of the image is an error.  The header and
	   metadata are cut at each byte, the tensor data more coarsely. */
	copy_image();
	for (n = 0; n < image_size; n += (n < 8192 ? 1 : 211)) {
		err = open_copy(n, sizeof(arena2_mem));
		ASSERT(err != LL_OK, "truncated image refused");
		count++;
	}
	ASSERT(open_copy(image_size - 1, sizeof(arena2_mem)) == LL_E_TENSOR,
	       "one byte short is a tensor error");
	ASSERT(open_copy(image_size, sizeof(arena2_mem)) == LL_OK,
	       "intact copy loads");

	/* Wrong magic and unsupported version. */
	image2[0] = 'g';
	ASSERT(open_copy(image_size, sizeof(arena2_mem)) == LL_E_GGUF
	       && model2.gguf_err == GGUF_E_MAGIC, "bad magic");
	copy_image();
	image2[4] = 1;
	ASSERT(open_copy(image_size, sizeof(arena2_mem)) == LL_E_GGUF
	       && model2.gguf_err == GGUF_E_VERSION, "version 1 refused");

	/* A head count that does not divide the embedding width.  The
	   value follows the key and its 4-byte type. */
	copy_image();
	off = find_bytes(image2, image_size, "llama.attention.head_count");
	ASSERT(off < image_size, "head_count key present");
	off += ll_strlen("llama.attention.head_count") + 4;
	ASSERT(image2[off] == FX_HEADS, "head_count value located");
	image2[off] = 5;
	err = open_copy(image_size, sizeof(arena2_mem));
	ASSERT(err == LL_E_CONFIG, "bad head count");
	ASSERT(gguf_str_eq(gguf_get_str(&model.gguf, "general.architecture"),
			   "llama")
	       && bytes_eq(model2.err_name, "llama.attention.head_count", 27),
	       "config error names the key");

	/* A tensor of a type the port does not decode (12 is Q4_K).  The
	   type follows the name, ndim and two dimensions. */
	copy_image();
	off = find_bytes(image2, image_size, "blk.1.attn_q.weight");
	ASSERT(off < image_size, "tensor name present");
	off += ll_strlen("blk.1.attn_q.weight") + 4 + 16;
	ASSERT(image2[off] == LT_Q8_0, "tensor type located");
	image2[off] = 12;
	err = open_copy(image_size, sizeof(arena2_mem));
	ASSERT(err == LL_E_TENSOR
	       && bytes_eq(model2.err_name, "blk.1.attn_q.weight", 20),
	       "unsupported tensor type names the tensor");

	/* A tensor whose shape disagrees with the configuration. */
	copy_image();
	off = find_bytes(image2, image_size, "blk.0.ffn_up.weight");
	off += ll_strlen("blk.0.ffn_up.weight") + 4;
	ASSERT(image2[off] == FX_DIM, "tensor dimension located");
	image2[off] = FX_DIM + 32;
	err = open_copy(image_size, sizeof(arena2_mem));
	ASSERT(err == LL_E_TENSOR
	       && bytes_eq(model2.err_name, "blk.0.ffn_up.weight", 20),
	       "misshapen tensor names the tensor");

	/* A tensor placed past the end of the image.  The offset follows
	   the type. */
	copy_image();
	off = find_bytes(image2, image_size, "output_norm.weight");
	off += ll_strlen("output_norm.weight") + 4 + 8 + 4;
	image2[off + 3] = 0x7f;
	err = open_copy(image_size, sizeof(arena2_mem));
	ASSERT(err == LL_E_TENSOR
	       && bytes_eq(model2.err_name, "output_norm.weight", 19),
	       "out-of-bounds tensor names the tensor");

	/* A score array shorter than the token list. */
	copy_image();
	off = find_bytes(image2, image_size, "tokenizer.ggml.scores");
	off += ll_strlen("tokenizer.ggml.scores") + 4 + 4;
	ASSERT(image2[off] == (FXE_VOCAB & 0xff), "score count located");
	image2[off]--;
	err = open_copy(image_size, sizeof(arena2_mem));
	ASSERT(err != LL_OK, "inconsistent vocabulary refused");

	/* Arenas too small at every stage of loading. */
	copy_image();
	for (n = 0; n < arena.used; n += 512) {
		err = open_copy(image_size, n);
		ASSERT(err == LL_E_NOMEM, "small arena refused");
	}

	printf("llama: %u truncations and 7 corruptions refused, arena "
	       "exhaustion reported\n", count);
}

#ifndef LLAMA_HOST_TEST

/*
 * Leg 9: streaming over Mach IPC.  llama.limbo streams tokens down a
 * Limbo channel; here each token's text crosses the kernel as a Mach
 * message, sent to a port and received back before the next token is
 * computed.
 */

#define PIECE_MSG_ID	0x4c4c4d41	/* "LLMA" */
#define PIECE_MAX	60

struct piece_msg {
	mach_msg_header_t header;
	mach_msg_type_t type;
	uint32_t len;
	char data[PIECE_MAX];
};

struct ipc_stream {
	mach_port_t port;
	char text[TEXT_MAX];
	uint32_t len;
	uint32_t messages;
};

static int ipc_emit(void *arg, int32_t token, const char *piece, uint32_t len)
{
	struct ipc_stream *st = (struct ipc_stream *) arg;
	struct piece_msg msg;
	kern_return_t err;
	uint32_t i;

	(void) token;
	ASSERT(len <= PIECE_MAX, "piece fits a message");

	msg.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
	msg.header.msgh_remote_port = st->port;
	msg.header.msgh_local_port = MACH_PORT_NULL;
	msg.header.msgh_id = PIECE_MSG_ID;
	msg.header.msgh_size = sizeof(msg);
	msg.type.msgt_name = MACH_MSG_TYPE_BYTE;
	msg.type.msgt_size = 8;
	msg.type.msgt_number = sizeof(msg.len) + sizeof(msg.data);
	msg.type.msgt_inline = TRUE;
	msg.type.msgt_longform = FALSE;
	msg.type.msgt_deallocate = FALSE;
	msg.type.msgt_unused = 0;
	msg.len = len;
	for (i = 0; i < PIECE_MAX; i++)
		msg.data[i] = i < len ? piece[i] : 0;

	err = mach_msg(&msg.header, MACH_SEND_MSG, msg.header.msgh_size, 0,
		       MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	ASSERT_RET(err, "mach_msg send token");

	msg.len = 0;
	for (i = 0; i < PIECE_MAX; i++)
		msg.data[i] = 0;

	err = mach_msg(&msg.header, MACH_RCV_MSG, 0, sizeof(msg), st->port,
		       MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	ASSERT_RET(err, "mach_msg receive token");
	ASSERT(msg.header.msgh_id == PIECE_MSG_ID, "message id preserved");
	ASSERT(msg.len == len && st->len + len <= TEXT_MAX, "piece length");

	for (i = 0; i < msg.len; i++)
		st->text[st->len++] = msg.data[i];
	st->messages++;
	return 0;
}

static void test_ipc_leg(void)
{
	static uint32_t idx[FXE_VOCAB];
	struct ls_config cfg;
	struct ls_state samp;
	struct ipc_stream st;
	kern_return_t err;
	int32_t n;

	err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				 &st.port);
	ASSERT_RET(err, "mach_port_allocate");
	st.len = 0;
	st.messages = 0;

	ls_default_config(&cfg);
	ls_init(&samp, &cfg, idx, FXE_VOCAB);
	n = ll_stream(&model, &samp, FXE_PROMPT, ll_strlen(FXE_PROMPT),
		      FXE_N_GEN, ipc_emit, &st);
	ASSERT(n == FXE_N_SAMPLED && st.messages == FXE_N_SAMPLED,
	       "one message per token");
	ASSERT(st.len == sizeof(FXE_SAMPLED_TEXT) - 1
	       && bytes_eq(st.text, FXE_SAMPLED_TEXT, st.len),
	       "text reassembled from messages");

	err = mach_port_destroy(mach_task_self(), st.port);
	ASSERT_RET(err, "mach_port_destroy");

	printf("llama: %u tokens streamed through a Mach port\n", st.messages);
}

#endif /* !LLAMA_HOST_TEST */

static void run_all(void)
{
	test_image_leg();
	test_config_leg();
	test_tokenizer_leg();
	test_forward_leg();
	test_generate_leg();
	test_chat_leg();
	test_variants_leg();
	test_errors_leg();
#ifndef LLAMA_HOST_TEST
	test_ipc_leg();
#endif
	printf("llama model test: PASS\n");
}

#ifdef LLAMA_HOST_TEST

/* `--dump DIR` writes the fixture images for scripts/llama-reference.py. */
static int dump(const char *dir, const char *name, unsigned flags)
{
	char path[512];
	size_t n = fx_build_model(image, sizeof(image), flags);
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	f = fopen(path, "wb");
	if (f == NULL || n == 0 || fwrite(image, 1, n, f) != n) {
		printf("cannot write %s\n", path);
		return 1;
	}
	fclose(f);
	return 0;
}

int main(int argc, char *argv[])
{
	if (argc == 3 && strcmp(argv[1], "--dump") == 0)
		return dump(argv[2], "model.gguf", 0)
		       || dump(argv[2], "model-tied.gguf", FX_TIED)
		       || dump(argv[2], "model-align64.gguf", FX_ALIGN64)
		       || dump(argv[2], "model-novocab.gguf", FX_NO_VOCAB);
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
