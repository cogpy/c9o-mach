/*
 * Score-based BPE tokenizer (SentencePiece style) for freestanding
 * Mach test modules.
 *
 * Copyright (C) 2026 llama.limbo authors
 *
 * Ported to C from llama.limbo (lib/tokenizer.b, module/tokenizer.m),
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
 * Encoding: the text is split into UTF-8 code points, then the
 * adjacent pair whose concatenation is the highest-scoring vocabulary
 * entry is merged, repeatedly, until no pair forms an entry.  A code
 * point left without an entry is emitted as one "<0xXX>" byte token
 * per byte.
 *
 * Differences from the Limbo source (see docs/llama-inference.md):
 *   - Initial segmentation is per code point, not per byte, so
 *     vocabulary entries containing non-ASCII characters can match.
 *   - Byte fallback is applied after merging rather than before.
 *   - escape_spaces maps U+0020 to U+2581 before matching and
 *     add_space_prefix prepends one space, as SentencePiece
 *     vocabularies expect.  Both are off after ltk_vocab_init, which
 *     gives the Limbo behaviour of matching the text as written.
 *   - BOS and EOS are added to an empty input when requested.
 *   - ltk_encode_ex can recognise control tokens spelled out in the
 *     text, which the chat template needs.
 *   - The lookup index is heap-sorted and duplicates resolve to the
 *     lowest id.
 *   - No allocation: the caller supplies the workspace.
 */

#ifndef _LLAMA_TOKENIZER_H_
#define _LLAMA_TOKENIZER_H_

#include <stddef.h>
#include <stdint.h>

/* Token types, mirroring llama_token_type. */
#define LTK_NORMAL	1
#define LTK_UNKNOWN	2
#define LTK_CONTROL	3
#define LTK_USERDEF	4
#define LTK_UNUSED	5
#define LTK_BYTE	6

/* A token's text.  Not NUL-terminated. */
struct ltk_tok {
	const char *p;
	uint32_t n;
};

struct ltk_vocab {
	uint32_t size;
	const struct ltk_tok *tokens;	/* [size] */
	const double *scores;		/* [size] merge scores; NULL = all zero */
	const int32_t *types;		/* [size] LTK_* types; may be NULL */

	int32_t bos_id;
	int32_t eos_id;
	int32_t pad_id;
	int32_t unk_id;

	int escape_spaces;		/* encode: U+0020 becomes U+2581 */
	int add_space_prefix;		/* encode: prepend one space */

	uint32_t *index;		/* [size] ids sorted by token text */
	int32_t byte_id[256];		/* id of "<0xXX>" per byte, or -1 */
};

/* One piece of the text being merged. */
struct ltk_slot {
	uint32_t off;		/* into the normalised text */
	uint32_t len;
	int32_t id;		/* vocabulary id, or -1 */
	int32_t next;		/* next live slot, or -1 */
};

/* Caller-provided scratch space for ltk_encode. */
struct ltk_work {
	char *text;
	uint32_t text_cap;
	struct ltk_slot *slots;
	uint32_t slot_cap;
};

/* Workspace sizes that always suffice for an input of n bytes. */
#define LTK_WORK_TEXT(n)	(3 * (n) + 3)
#define LTK_WORK_SLOTS(n)	((n) + 1)

/* Most ids an input of n bytes can produce: three byte tokens per input
   byte or prefix, one id per special token, plus BOS and EOS. */
#define LTK_MAX_IDS(n)		(4 * (n) + 5)

/* Order two byte strings: bytewise, a proper prefix sorting first. */
static inline int ltk_bytes_cmp(const char *a, uint32_t an,
				const char *b, uint32_t bn)
{
	uint32_t n = an < bn ? an : bn;
	uint32_t i;

	for (i = 0; i < n; i++)
		if (a[i] != b[i])
			return (unsigned char) a[i] < (unsigned char) b[i] ? -1 : 1;
	if (an == bn)
		return 0;
	return an < bn ? -1 : 1;
}

/* Index order: by text, then by id. */
static inline int ltk_index_cmp(const struct ltk_vocab *v, uint32_t a,
				uint32_t b)
{
	int c = ltk_bytes_cmp(v->tokens[a].p, v->tokens[a].n,
			      v->tokens[b].p, v->tokens[b].n);

	if (c != 0)
		return c;
	if (a == b)
		return 0;
	return a < b ? -1 : 1;
}

static inline void ltk_index_sift(const struct ltk_vocab *v, uint32_t root,
				  uint32_t n)
{
	uint32_t *ix = v->index;
	uint32_t child, t;

	for (;;) {
		child = 2 * root + 1;
		if (child >= n)
			return;
		if (child + 1 < n && ltk_index_cmp(v, ix[child], ix[child + 1]) < 0)
			child++;
		if (ltk_index_cmp(v, ix[root], ix[child]) >= 0)
			return;
		t = ix[root];
		ix[root] = ix[child];
		ix[child] = t;
		root = child;
	}
}

/*
 * Look up a token by text.  Returns its id, the lowest one when the
 * vocabulary holds duplicates, or -1 when absent.
 */
static inline int32_t ltk_find(const struct ltk_vocab *v, const char *p,
			       uint32_t n)
{
	uint32_t lo = 0, hi = v->size, mid, id;

	while (lo < hi) {
		mid = lo + (hi - lo) / 2;
		id = v->index[mid];
		if (ltk_bytes_cmp(v->tokens[id].p, v->tokens[id].n, p, n) < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo < v->size) {
		id = v->index[lo];
		if (ltk_bytes_cmp(v->tokens[id].p, v->tokens[id].n, p, n) == 0)
			return (int32_t) id;
	}
	return -1;
}

/*
 * Set up a vocabulary over caller-owned arrays.
 *
 * tokens, scores and types are indexed by token id; scores and types
 * may be NULL.  index is scratch for size entries that the vocabulary
 * keeps.  pad_id starts at -1 and unk_id at 0; both flags start off.
 */
static inline void ltk_vocab_init(struct ltk_vocab *v,
				  const struct ltk_tok *tokens,
				  const double *scores, const int32_t *types,
				  uint32_t size, int32_t bos_id, int32_t eos_id,
				  uint32_t *index)
{
	static const char hex[] = "0123456789ABCDEF";
	char name[6];
	uint32_t i, t;

	v->size = size;
	v->tokens = tokens;
	v->scores = scores;
	v->types = types;
	v->bos_id = bos_id;
	v->eos_id = eos_id;
	v->pad_id = -1;
	v->unk_id = 0;
	v->escape_spaces = 0;
	v->add_space_prefix = 0;
	v->index = index;

	/* Heap sort: O(size log size) and no recursion. */
	for (i = 0; i < size; i++)
		index[i] = i;
	for (i = size / 2; i > 0; i--)
		ltk_index_sift(v, i - 1, size);
	for (i = size; i > 1; i--) {
		t = index[0];
		index[0] = index[i - 1];
		index[i - 1] = t;
		ltk_index_sift(v, 0, i - 1);
	}

	name[0] = '<';
	name[1] = '0';
	name[2] = 'x';
	name[5] = '>';
	for (i = 0; i < 256; i++) {
		name[3] = hex[i >> 4];
		name[4] = hex[i & 0xf];
		v->byte_id[i] = ltk_find(v, name, 6);
	}
}

static inline int ltk_hexdigit(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/*
 * Decode one token id into out[cap].
 *
 * A token of type LTK_BYTE spelled "<0xXX>" becomes that byte.  In any
 * other token, U+2581 becomes a space.  Returns the number of bytes
 * written, which never exceeds the token's own length; 0 for an id
 * outside the vocabulary; -1 when cap is too small.
 */
static inline int32_t ltk_decode_token(const struct ltk_vocab *v, int32_t id,
				       char *out, uint32_t cap)
{
	const char *p;
	uint32_t n, i, k = 0;
	int hi, lo;

	if (id < 0 || (uint32_t) id >= v->size)
		return 0;
	p = v->tokens[id].p;
	n = v->tokens[id].n;

	if (v->types != NULL && v->types[id] == LTK_BYTE
	    && n >= 6 && p[0] == '<' && p[1] == '0' && p[2] == 'x') {
		hi = ltk_hexdigit(p[3]);
		lo = ltk_hexdigit(p[4]);
		if (hi >= 0 && lo >= 0) {
			if (cap < 1)
				return -1;
			out[0] = (char) (hi * 16 + lo);
			return 1;
		}
	}

	for (i = 0; i < n; i++) {
		if (k >= cap)
			return -1;
		if (i + 2 < n && (unsigned char) p[i] == 0xe2
		    && (unsigned char) p[i + 1] == 0x96
		    && (unsigned char) p[i + 2] == 0x81) {
			out[k++] = ' ';
			i += 2;
		} else {
			out[k++] = p[i];
		}
	}
	return (int32_t) k;
}

/*
 * Decode a token sequence into out[cap] and NUL-terminate it.
 *
 * When the vocabulary has add_space_prefix set, the space that encoding
 * prepended is dropped again: one leading space is removed from the
 * first token that is not a control token.
 *
 * Returns the string length, or -1 when cap is too small.
 */
static inline int32_t ltk_decode(const struct ltk_vocab *v, const int32_t *ids,
				 uint32_t n, char *out, uint32_t cap)
{
	uint32_t len = 0, i, j;
	int strip = v->add_space_prefix;
	int32_t k, id;

	for (i = 0; i < n; i++) {
		id = ids[i];
		k = ltk_decode_token(v, id, out + len, cap - len);
		if (k < 0)
			return -1;
		if (strip && k > 0
		    && !(v->types != NULL && v->types[id] == LTK_CONTROL)) {
			if (out[len] == ' ') {
				for (j = 1; j < (uint32_t) k; j++)
					out[len + j - 1] = out[len + j];
				k--;
			}
			strip = 0;
		}
		len += (uint32_t) k;
	}
	if (len >= cap)
		return -1;
	out[len] = '\0';
	return (int32_t) len;
}

/* Length of the UTF-8 sequence at p, of which n bytes are available.
   A byte that does not start a complete sequence counts as length 1. */
static inline uint32_t ltk_utf8_len(const char *p, uint32_t n)
{
	unsigned char c = (unsigned char) p[0];
	uint32_t want, i;

	if (c < 0xc2)
		return 1;
	else if (c < 0xe0)
		want = 2;
	else if (c < 0xf0)
		want = 3;
	else if (c < 0xf5)
		want = 4;
	else
		return 1;
	if (want > n)
		return 1;
	for (i = 1; i < want; i++)
		if (((unsigned char) p[i] & 0xc0) != 0x80)
			return 1;
	return want;
}

/*
 * Encode one run of plain text, appending its ids at out[*cnt].
 * prefix selects the leading space when the vocabulary asks for one.
 * Returns 0, or -1 when out or work is too small.
 */
static inline int ltk_encode_piece(const struct ltk_vocab *v, const char *text,
				   uint32_t n, int prefix, int32_t *out,
				   uint32_t out_cap, uint32_t *cnt,
				   const struct ltk_work *work)
{
	struct ltk_slot *s = work->slots;
	char *t = work->text;
	uint32_t tn = 0, ns = 0;
	uint32_t i, k;
	int32_t cur, nxt, id, best_id, best_pos;
	double sc, best_score;

	if (n == 0)
		return 0;

	/* Normalise the text. */
	if ((uint64_t) n * 3 + 3 > work->text_cap)
		return -1;
	if (prefix && v->add_space_prefix) {
		if (v->escape_spaces) {
			t[tn++] = (char) 0xe2;
			t[tn++] = (char) 0x96;
			t[tn++] = (char) 0x81;
		} else {
			t[tn++] = ' ';
		}
	}
	for (i = 0; i < n; i++) {
		if (text[i] == ' ' && v->escape_spaces) {
			t[tn++] = (char) 0xe2;
			t[tn++] = (char) 0x96;
			t[tn++] = (char) 0x81;
		} else {
			t[tn++] = text[i];
		}
	}

	/* One slot per code point. */
	for (i = 0; i < tn; i += k) {
		k = ltk_utf8_len(t + i, tn - i);
		if (ns >= work->slot_cap)
			return -1;
		s[ns].off = i;
		s[ns].len = k;
		s[ns].id = ltk_find(v, t + i, k);
		s[ns].next = (int32_t) ns + 1;
		ns++;
	}
	s[ns - 1].next = -1;

	/* Merge the best-scoring adjacent pair until none is left.  On
	   equal scores the leftmost pair wins. */
	for (;;) {
		best_score = 0.0;
		best_id = -1;
		best_pos = -1;
		for (cur = 0; (nxt = s[cur].next) >= 0; cur = nxt) {
			id = ltk_find(v, t + s[cur].off, s[cur].len + s[nxt].len);
			if (id < 0)
				continue;
			sc = v->scores != NULL ? v->scores[id] : 0.0;
			if (best_id < 0 || sc > best_score) {
				best_score = sc;
				best_id = id;
				best_pos = cur;
			}
		}
		if (best_pos < 0)
			break;
		nxt = s[best_pos].next;
		s[best_pos].len += s[nxt].len;
		s[best_pos].id = best_id;
		s[best_pos].next = s[nxt].next;
	}

	/* Emit, falling back to byte tokens for unmatched pieces. */
	for (cur = 0; cur >= 0; cur = s[cur].next) {
		if (s[cur].id >= 0) {
			if (*cnt >= out_cap)
				return -1;
			out[(*cnt)++] = s[cur].id;
			continue;
		}
		for (i = 0; i < s[cur].len; i++) {
			id = v->byte_id[(unsigned char) t[s[cur].off + i]];
			if (id < 0)
				id = v->unk_id >= 0 ? v->unk_id : 0;
			if (*cnt >= out_cap)
				return -1;
			out[(*cnt)++] = id;
		}
	}
	return 0;
}

/*
 * Longest control or user-defined token spelled at the start of
 * text[n].  Returns its id, or -1 when there is none.
 */
static inline int32_t ltk_match_special(const struct ltk_vocab *v,
					const char *text, uint32_t n)
{
	int32_t best = -1;
	uint32_t best_len = 0, id, len, i;
	const char *p;

	if (v->types == NULL)
		return -1;
	for (id = 0; id < v->size; id++) {
		if (v->types[id] != LTK_CONTROL && v->types[id] != LTK_USERDEF)
			continue;
		len = v->tokens[id].n;
		if (len == 0 || len > n || len <= best_len)
			continue;
		p = v->tokens[id].p;
		for (i = 0; i < len && p[i] == text[i]; i++)
			;
		if (i == len) {
			best = (int32_t) id;
			best_len = len;
		}
	}
	return best;
}

/*
 * Encode text[n] into token ids.
 *
 * add_bos and add_eos add the vocabulary's BOS and EOS ids when those
 * are non-negative.  With parse_special, a control or user-defined
 * token spelled out in the text (for example "<|eot_id|>") becomes that
 * token's id and the text between such tokens is encoded on its own;
 * without it the whole text is encoded as written.
 *
 * work must provide at least LTK_WORK_TEXT(n) text bytes and
 * LTK_WORK_SLOTS(n) slots.  An out array of LTK_MAX_IDS(n) entries
 * always holds the result.
 *
 * Returns the number of ids written to out, or -1 when out or work is
 * too small.
 */
static inline int32_t ltk_encode_ex(const struct ltk_vocab *v, const char *text,
				    uint32_t n, int add_bos, int add_eos,
				    int parse_special, int32_t *out,
				    uint32_t out_cap, const struct ltk_work *work)
{
	uint32_t cnt = 0, start = 0, i = 0;
	int prefix = 1;
	int32_t id;

	if (add_bos && v->bos_id >= 0) {
		if (cnt >= out_cap)
			return -1;
		out[cnt++] = v->bos_id;
	}

	while (parse_special && i < n) {
		id = ltk_match_special(v, text + i, n - i);
		if (id < 0) {
			i++;
			continue;
		}
		if (ltk_encode_piece(v, text + start, i - start, prefix, out,
				     out_cap, &cnt, work) != 0)
			return -1;
		if (cnt >= out_cap)
			return -1;
		out[cnt++] = id;
		i += v->tokens[id].n;
		start = i;
		prefix = 1;	/* text after a special token starts afresh */
	}
	if (ltk_encode_piece(v, text + start, n - start, prefix, out, out_cap,
			     &cnt, work) != 0)
		return -1;

	if (add_eos && v->eos_id >= 0) {
		if (cnt >= out_cap)
			return -1;
		out[cnt++] = v->eos_id;
	}
	return (int32_t) cnt;
}

/* Encode text[n] as written, with no special-token parsing. */
static inline int32_t ltk_encode(const struct ltk_vocab *v, const char *text,
				 uint32_t n, int add_bos, int add_eos,
				 int32_t *out, uint32_t out_cap,
				 const struct ltk_work *work)
{
	return ltk_encode_ex(v, text, n, add_bos, add_eos, 0, out, out_cap,
			     work);
}

#endif /* _LLAMA_TOKENIZER_H_ */
