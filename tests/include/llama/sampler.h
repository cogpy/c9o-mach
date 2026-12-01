/*
 * Token sampling for freestanding Mach test modules: greedy,
 * temperature, top-k, min-p, top-p (nucleus) and Mirostat v1/v2.
 *
 * Copyright (C) 2026 llama.limbo authors
 *
 * Ported to C from llama.limbo (lib/sampler.b, module/sampler.m),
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
 *   - xorshift32 uses unsigned shifts, the published generator.  The
 *     Limbo source shifts a signed int right, which is not a bijection.
 *   - Top-k masks rejected logits to -infinity.  The Limbo source sets
 *     them to 0, which leaves them eligible after softmax.
 *   - Mirostat v1 and v2 follow the published algorithms (Basu et al.,
 *     2020): truncation by surprise against mu, and mu moving against
 *     the surprise error.  The Limbo versions truncate by cumulative
 *     probability, and v2 updates mu with the opposite sign.
 *   - Temperature is applied before Mirostat.
 *   - Categorical sampling renormalises after min-p.
 *   - top_p of 0 means off, as the Limbo interface documents; its code
 *     treats 0 as "keep one token".
 *   - Ranking uses a heap over one caller-provided index array, with
 *     ties broken towards the lower token id, in place of selection
 *     sorts over freshly allocated copies.
 */

#ifndef _LLAMA_SAMPLER_H_
#define _LLAMA_SAMPLER_H_

#include <stddef.h>
#include <stdint.h>

#include <llama/lmath.h>
#include <llama/tensor.h>

/* Tokens used by Mirostat v1 to estimate the Zipf exponent. */
#define LS_MIROSTAT_M	100

struct ls_config {
	double temperature;	/* 1.0 = unchanged; <= 0 selects greedy */
	int32_t top_k;		/* keep the k largest logits; 0 = off */
	double top_p;		/* nucleus mass; <= 0 or >= 1 = off */
	double min_p;		/* drop p < min_p * max p; 0 = off */
	int32_t mirostat;	/* 0 = off, 1 = v1, 2 = v2 */
	double mirostat_tau;	/* target surprise in bits */
	double mirostat_eta;	/* learning rate */
	uint32_t seed;
};

struct ls_state {
	struct ls_config cfg;
	double mu;		/* Mirostat surprise bound */
	uint32_t rng;		/* xorshift32 state, never 0 */
	uint32_t *idx;		/* scratch, one entry per vocabulary id */
	uint32_t idx_cap;
};

/* temperature 0.8, top_k 40, top_p 0.95, min_p 0.05, Mirostat off
   (tau 5.0, eta 0.1), seed 42. */
static inline void ls_default_config(struct ls_config *cfg)
{
	cfg->temperature = 0.8;
	cfg->top_k = 40;
	cfg->top_p = 0.95;
	cfg->min_p = 0.05;
	cfg->mirostat = 0;
	cfg->mirostat_tau = 5.0;
	cfg->mirostat_eta = 0.1;
	cfg->seed = 42;
}

/* idx is scratch for idx_cap entries; sampling over more than idx_cap
   candidates fails. */
static inline void ls_init(struct ls_state *s, const struct ls_config *cfg,
			   uint32_t *idx, uint32_t idx_cap)
{
	s->cfg = *cfg;
	s->mu = cfg->mirostat_tau * 2.0;
	s->rng = cfg->seed ? cfg->seed : 1;
	s->idx = idx;
	s->idx_cap = idx_cap;
}

/* xorshift32 (Marsaglia, shifts 13, 17, 5): uniform over [1, 2^32). */
static inline uint32_t ls_next_int(struct ls_state *s)
{
	uint32_t x = s->rng;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	s->rng = x;
	return x;
}

/* Uniform over [0, 1), from the low 24 bits. */
static inline double ls_next_real(struct ls_state *s)
{
	return (double) (ls_next_int(s) & 0xffffff) / 16777216.0;
}

/* Index of the largest element; the lowest index on ties. */
static inline uint32_t ls_argmax(const double *x, uint32_t n)
{
	uint32_t best = 0, i;

	for (i = 1; i < n; i++)
		if (x[i] > x[best])
			best = i;
	return best;
}

static inline void ls_apply_temperature(double *logits, uint32_t n, double temp)
{
	if (temp <= 0.0 || temp == 1.0)
		return;
	lt_scale(logits, 1.0 / temp, n);
}

/*
 * Ranking.  The index array is a max-heap ordered by value, the lower
 * id first among equals.  Each ls_rank_pop moves the current maximum
 * to the end of the live region, so after j pops the j largest entries
 * sit at idx[n - 1], idx[n - 2], ..., idx[n - j] in descending order.
 */

static inline int ls_rank_before(const double *v, uint32_t a, uint32_t b)
{
	return v[a] > v[b] || (v[a] == v[b] && a < b);
}

static inline void ls_rank_sift(uint32_t *idx, const double *v, uint32_t root,
				uint32_t n)
{
	uint32_t child, t;

	for (;;) {
		child = 2 * root + 1;
		if (child >= n)
			return;
		if (child + 1 < n && ls_rank_before(v, idx[child + 1], idx[child]))
			child++;
		if (!ls_rank_before(v, idx[child], idx[root]))
			return;
		t = idx[root];
		idx[root] = idx[child];
		idx[child] = t;
		root = child;
	}
}

static inline void ls_rank_init(uint32_t *idx, const double *v, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		idx[i] = i;
	for (i = n / 2; i > 0; i--)
		ls_rank_sift(idx, v, i - 1, n);
}

/* Remove the maximum of a heap of `live` entries and return its id. */
static inline uint32_t ls_rank_pop(uint32_t *idx, const double *v,
				   uint32_t live)
{
	uint32_t top = idx[0];

	idx[0] = idx[live - 1];
	idx[live - 1] = top;
	ls_rank_sift(idx, v, 0, live - 1);
	return top;
}

/*
 * Top-k: mask every logit below the k-th largest to -infinity.  Logits
 * equal to the k-th largest are all kept.  Returns 0, or -1 when n
 * exceeds the scratch capacity.
 */
static inline int ls_apply_topk(struct ls_state *s, double *logits, uint32_t n,
				uint32_t k)
{
	double threshold = 0.0;
	uint32_t i;

	if (k == 0 || k >= n)
		return 0;
	if (n > s->idx_cap)
		return -1;
	ls_rank_init(s->idx, logits, n);
	for (i = 0; i < k; i++)
		threshold = logits[ls_rank_pop(s->idx, logits, n - i)];
	for (i = 0; i < n; i++)
		if (logits[i] < threshold)
			logits[i] = -LM_INFINITY;
	return 0;
}

/* Min-p, on a probability distribution: zero every entry below
   p times the largest. */
static inline void ls_apply_minp(double *probs, uint32_t n, double p)
{
	double thresh;
	uint32_t i;

	if (p <= 0.0 || n == 0)
		return;
	thresh = probs[ls_argmax(probs, n)] * p;
	for (i = 0; i < n; i++)
		if (probs[i] < thresh)
			probs[i] = 0.0;
}

/*
 * Draw from the weights w[n], which need not sum to 1.  Returns the
 * chosen index, the largest weight's index when the weights sum to
 * zero, or -1 when n is 0.
 */
static inline int32_t ls_sample_dist(struct ls_state *s, const double *w,
				     uint32_t n)
{
	double sum = 0.0, r, cum = 0.0;
	uint32_t i, last = 0;

	if (n == 0)
		return -1;
	for (i = 0; i < n; i++)
		sum += w[i];
	if (!(sum > 0.0))
		return (int32_t) ls_argmax(w, n);
	r = ls_next_real(s) * sum;
	for (i = 0; i < n; i++) {
		if (w[i] <= 0.0)
			continue;
		cum += w[i];
		last = i;
		if (r < cum)
			return (int32_t) i;
	}
	return (int32_t) last;
}

/*
 * Nucleus sampling, on a probability distribution: draw from the
 * smallest set of most-probable tokens whose mass reaches p.
 * Returns the token id, or -1 when n is 0 or exceeds the scratch
 * capacity.
 */
static inline int32_t ls_sample_topp(struct ls_state *s, const double *probs,
				     uint32_t n, double p)
{
	double cum = 0.0, r, cumr = 0.0;
	uint32_t last = 0, i, id;

	if (n == 0 || n > s->idx_cap)
		return -1;
	ls_rank_init(s->idx, probs, n);
	while (last < n) {
		id = ls_rank_pop(s->idx, probs, n - last);
		cum += probs[id];
		last++;
		if (cum >= p)
			break;
	}
	r = ls_next_real(s) * cum;
	for (i = 0; i < last; i++) {
		id = s->idx[n - 1 - i];
		cumr += probs[id];
		if (r < cumr)
			return (int32_t) id;
	}
	return (int32_t) s->idx[n - last];
}

/* -log2(p) */
static inline double ls_surprise(double p)
{
	return -lm_log(p) / (LM_LN2_HI + LM_LN2_LO);
}

/*
 * Mirostat v2.  Tokens whose surprise exceeds mu are discarded (the
 * most probable token is always kept), one of the rest is drawn, and
 * mu moves by eta times the gap between the target and the observed
 * surprise.  logits are overwritten.  Returns the token id or -1.
 */
static inline int32_t ls_sample_mirostat_v2(struct ls_state *s, double *logits,
					    uint32_t n)
{
	double sum = 0.0;
	uint32_t i, top;
	int32_t id;

	if (n == 0)
		return -1;
	lt_softmax(logits, n);
	top = ls_argmax(logits, n);
	for (i = 0; i < n; i++) {
		if (i != top && !(ls_surprise(logits[i]) <= s->mu))
			logits[i] = 0.0;
		sum += logits[i];
	}
	id = ls_sample_dist(s, logits, n);
	s->mu -= s->cfg.mirostat_eta
		 * (ls_surprise(logits[id] / sum) - s->cfg.mirostat_tau);
	return id;
}

/*
 * Mirostat v1.  Estimates the Zipf exponent of the distribution from
 * its LS_MIROSTAT_M most probable tokens, derives the top-k cutoff that
 * should give surprise mu, draws from those k tokens and updates mu as
 * v2 does.  logits are overwritten.  Returns the token id, or -1 when
 * n is 0 or exceeds the scratch capacity.
 */
static inline int32_t ls_sample_mirostat_v1(struct ls_state *s, double *logits,
					    uint32_t n)
{
	double sum_tb = 0.0, sum_tt = 0.0, t, b, p0, p1;
	double s_hat, eps, kf, sum = 0.0, r, cum = 0.0;
	uint32_t m, k, i, id, pick;

	if (n == 0 || n > s->idx_cap)
		return -1;
	lt_softmax(logits, n);
	ls_rank_init(s->idx, logits, n);

	/* Least-squares slope of log p against log rank. */
	m = n < LS_MIROSTAT_M ? n : LS_MIROSTAT_M;
	for (i = 0; i < m; i++)
		(void) ls_rank_pop(s->idx, logits, n - i);
	for (i = 0; i + 1 < m; i++) {
		p0 = logits[s->idx[n - 1 - i]];
		p1 = logits[s->idx[n - 2 - i]];
		if (!(p1 > 0.0))
			break;
		t = lm_log((double) (i + 2) / (double) (i + 1));
		b = lm_log(p0 / p1);
		sum_tb += t * b;
		sum_tt += t * t;
	}
	s_hat = sum_tb / sum_tt;
	eps = s_hat - 1.0;
	kf = lm_pow(eps * lm_pow(2.0, s->mu)
		    / (1.0 - lm_pow((double) n, -eps)), 1.0 / s_hat);

	/* NaN and anything below 1 select a single token. */
	if (!(kf >= 1.0))
		k = 1;
	else if (kf >= (double) n)
		k = n;
	else
		k = (uint32_t) kf;

	for (i = m; i < k; i++)
		(void) ls_rank_pop(s->idx, logits, n - i);
	for (i = 0; i < k; i++)
		sum += logits[s->idx[n - 1 - i]];

	pick = s->idx[n - k];
	r = ls_next_real(s) * sum;
	for (i = 0; i < k; i++) {
		id = s->idx[n - 1 - i];
		cum += logits[id];
		if (r < cum) {
			pick = id;
			break;
		}
	}
	s->mu -= s->cfg.mirostat_eta
		 * (ls_surprise(logits[pick] / sum) - s->cfg.mirostat_tau);
	return (int32_t) pick;
}

/*
 * Sample one token id from raw logits[n].  logits are overwritten.
 *
 * Order: greedy when temperature <= 0; otherwise temperature, then
 * Mirostat if selected, else top-k, softmax, min-p and top-p.
 *
 * Returns the token id, or -1 when n is 0 or exceeds the scratch
 * capacity.
 */
static inline int32_t ls_sample(struct ls_state *s, double *logits, uint32_t n)
{
	const struct ls_config *cfg = &s->cfg;

	if (n == 0)
		return -1;
	if (cfg->temperature <= 0.0)
		return (int32_t) ls_argmax(logits, n);

	ls_apply_temperature(logits, n, cfg->temperature);

	if (cfg->mirostat == 1)
		return ls_sample_mirostat_v1(s, logits, n);
	if (cfg->mirostat == 2)
		return ls_sample_mirostat_v2(s, logits, n);

	if (cfg->top_k > 0
	    && ls_apply_topk(s, logits, n, (uint32_t) cfg->top_k) != 0)
		return -1;

	lt_softmax(logits, n);

	if (cfg->min_p > 0.0)
		ls_apply_minp(logits, n, cfg->min_p);

	if (cfg->top_p > 0.0 && cfg->top_p < 1.0)
		return ls_sample_topp(s, logits, n, cfg->top_p);

	return ls_sample_dist(s, logits, n);
}

#endif /* _LLAMA_SAMPLER_H_ */
