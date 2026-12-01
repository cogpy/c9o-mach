#!/usr/bin/env python3
"""Independent reference for the llama port's tests.

The QEMU tests build a small synthetic LLaMA model in memory
(tests/include/llama/fixture.h) and compare what the C port computes
against the constants in tests/include/llama/expect.h.  This script
produces those constants without using any of the C code:

  * the model image is read with the official `gguf` package, which
    also decodes the quantised tensors;
  * the forward pass is recomputed in numpy over whole sequences with a
    causal mask, where the C code runs token by token over a key/value
    cache;
  * the tokenizer follows llama.cpp's SentencePiece algorithm (a
    priority queue of bigrams), where the C code rescans for the best
    pair after every merge;
  * the samplers are written from the published algorithms.

Usage:
    llama-reference.py DIR                  print expect.h
    llama-reference.py DIR --verify FILE    compare against FILE

DIR holds the images written by the host build of the model test
(`test-llama-model --dump DIR`).  --verify compares text exactly and
numbers to a relative tolerance, since the last digits of a float
depend on the platform's summation order.

Requires numpy and gguf (pip install numpy gguf).
"""

import heapq
import math
import os
import re
import sys

import numpy as np
from gguf import GGUFReader, quants

SPACE = "▁".encode()

TOK_CONTROL = 3
TOK_USERDEF = 4
TOK_BYTE = 6

PROMPT = b"the cat sat on the mat."
PROBES = [0, 5, 100, 339]
N_GEN = 12


def fnv1a(data):
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


class Model:
    def __init__(self, path):
        with open(path, "rb") as f:
            self.raw = f.read()
        r = GGUFReader(path)

        def meta(key, default=None):
            f = r.fields.get(key)
            return default if f is None else f.contents()

        self.dim = meta("llama.embedding_length")
        self.n_layers = meta("llama.block_count")
        self.n_heads = meta("llama.attention.head_count")
        self.n_kv = meta("llama.attention.head_count_kv", self.n_heads)
        self.seq_len = meta("llama.context_length")
        self.theta = float(meta("llama.rope.freq_base", 10000.0))
        self.eps = float(meta("llama.attention.layer_norm_rms_epsilon", 1e-5))
        self.head_dim = self.dim // self.n_heads

        t = {x.name: quants.dequantize(x.data, x.tensor_type).astype(np.float64)
             for x in r.tensors}
        self.emb = t["token_embd.weight"]
        self.out_norm = t["output_norm.weight"]
        self.out = t.get("output.weight", self.emb)
        self.layers = []
        for l in range(self.n_layers):
            p = "blk.%d." % l
            self.layers.append({k: t[p + k + ".weight"] for k in (
                "attn_norm", "ffn_norm", "attn_q", "attn_k", "attn_v",
                "attn_output", "ffn_gate", "ffn_up", "ffn_down")})

        toks = meta("tokenizer.ggml.tokens")
        self.has_vocab = toks is not None
        if self.has_vocab:
            self.tokens = [s.encode() for s in toks]
            self.scores = [float(np.float32(s))
                           for s in meta("tokenizer.ggml.scores")]
            self.types = list(meta("tokenizer.ggml.token_type"))
        else:
            self.tokens = [str(i).encode() for i in range(self.emb.shape[0])]
            self.scores = [-float(i) for i in range(len(self.tokens))]
            self.types = None
        self.vocab = len(self.tokens)
        self.bos = meta("tokenizer.ggml.bos_token_id", 1)
        self.eos = meta("tokenizer.ggml.eos_token_id", 2)
        self.unk = meta("tokenizer.ggml.unknown_token_id", 0)
        self.tok_id = {}
        for i, s in enumerate(self.tokens):
            self.tok_id.setdefault(s, i)
        self.eot = self.tok_id.get(b"<|eot_id|>", -1)

    # -- forward pass ---------------------------------------------------

    def rmsnorm(self, x, w):
        return x / np.sqrt(np.mean(x * x, axis=-1, keepdims=True) + self.eps) * w

    def logits(self, ids):
        """Logits [len(ids), vocab] for a whole sequence."""
        T, hd, nh, nkv = len(ids), self.head_dim, self.n_heads, self.n_kv
        x = self.emb[ids]
        freq = self.theta ** (-np.arange(0, hd, 2) / hd)
        ang = np.arange(T)[:, None] * freq[None, :]
        cos, sin = np.cos(ang)[:, None, :], np.sin(ang)[:, None, :]

        def rope(v, heads):
            v = v.reshape(T, heads, hd // 2, 2)
            a, b = v[..., 0], v[..., 1]
            return np.stack([a * cos - b * sin, a * sin + b * cos],
                            axis=-1).reshape(T, heads, hd)

        mask = np.triu(np.full((T, T), -np.inf), k=1)
        for L in self.layers:
            h = self.rmsnorm(x, L["attn_norm"])
            q = rope(h @ L["attn_q"].T, nh)
            k = rope(h @ L["attn_k"].T, nkv)
            v = (h @ L["attn_v"].T).reshape(T, nkv, hd)
            k = np.repeat(k, nh // nkv, axis=1)
            v = np.repeat(v, nh // nkv, axis=1)
            att = np.einsum("thd,shd->hts", q, k) / math.sqrt(hd) + mask[None]
            att = np.exp(att - att.max(axis=-1, keepdims=True))
            att /= att.sum(axis=-1, keepdims=True)
            o = np.einsum("hts,shd->thd", att, v).reshape(T, self.dim)
            x = x + o @ L["attn_output"].T
            h = self.rmsnorm(x, L["ffn_norm"])
            g = h @ L["ffn_gate"].T
            x = x + (g / (1.0 + np.exp(-g)) * (h @ L["ffn_up"].T)) @ L["ffn_down"].T
        return self.rmsnorm(x, self.out_norm) @ self.out.T

    # -- tokenizer (llama.cpp llm_tokenizer_spm) ------------------------

    def _spm(self, text):
        """Tokenise escaped text with the bigram priority queue."""
        syms = []
        i = 0
        while i < len(text):
            c = text[i]
            n = 1 if c < 0xC0 else 2 if c < 0xE0 else 3 if c < 0xF0 else 4
            n = min(n, len(text) - i)
            syms.append([text[i:i + n], len(syms) - 1, len(syms) + 1])
            i += n
        if not syms:
            return []
        syms[-1][2] = -1
        heap = []
        rev = {}

        def add(left, right):
            if left < 0 or right < 0:
                return
            s = syms[left][0] + syms[right][0]
            tid = self.tok_id.get(s)
            if tid is None:
                return
            heapq.heappush(heap, (-self.scores[tid], left, right, len(s)))
            rev[s] = (syms[left][0], syms[right][0])

        for j in range(1, len(syms)):
            add(j - 1, j)
        while heap:
            _, left, right, size = heapq.heappop(heap)
            ls, rs = syms[left], syms[right]
            if not ls[0] or not rs[0] or len(ls[0]) + len(rs[0]) != size:
                continue
            ls[0] += rs[0]
            rs[0] = b""
            ls[2] = rs[2]
            if rs[2] >= 0:
                syms[rs[2]][1] = left
            add(ls[1], left)
            add(left, ls[2])

        out = []

        def resegment(s):
            tid = self.tok_id.get(s)
            if tid is not None:
                out.append(tid)
            elif s in rev:
                resegment(rev[s][0])
                resegment(rev[s][1])
            else:
                for b in s:
                    out.append(self.tok_id.get(b"<0x%02X>" % b, self.unk))

        j = 0
        while j >= 0:
            resegment(syms[j][0])
            j = syms[j][2]
        return out

    def encode(self, text, bos=True, eos=False, special=False):
        frags = [text]
        if special and self.types is not None:
            specials = sorted(
                (i for i, t in enumerate(self.types)
                 if t in (TOK_CONTROL, TOK_USERDEF)),
                key=lambda i: -len(self.tokens[i]))
            for sid in specials:
                nxt = []
                for f in frags:
                    if isinstance(f, int):
                        nxt.append(f)
                        continue
                    parts = f.split(self.tokens[sid])
                    for n, p in enumerate(parts):
                        if n:
                            nxt.append(sid)
                        if p:
                            nxt.append(p)
                frags = nxt
        out = [self.bos] if bos else []
        prev_special = True
        for f in frags:
            if isinstance(f, int):
                out.append(f)
                prev_special = True
            elif f:
                if prev_special:
                    f = b" " + f
                out += self._spm(f.replace(b" ", SPACE))
                prev_special = False
        if eos:
            out.append(self.eos)
        return out

    def decode(self, ids):
        out = b""
        for i in ids:
            s = self.tokens[i]
            if self.types is not None and self.types[i] == TOK_BYTE:
                out += bytes([int(s[3:5], 16)])
            else:
                out += s.replace(SPACE, b" ")
        return out

    # -- generation -----------------------------------------------------

    def generate(self, prompt_ids, sampler, max_tokens):
        ids = list(prompt_ids)
        out = []
        while len(ids) <= self.seq_len:
            nxt = sampler.sample(self.logits(ids)[-1].copy())
            if nxt in (self.eos, self.eot):
                break
            out.append(nxt)
            if len(out) >= max_tokens:
                break
            ids.append(nxt)
        return out


def softmax(x):
    e = np.exp(x - x.max())
    return e / e.sum()


class Sampler:
    """temperature -> (mirostat | top-k -> softmax -> min-p -> top-p)"""

    def __init__(self, temperature=0.8, top_k=40, top_p=0.95, min_p=0.05,
                 mirostat=0, tau=5.0, eta=0.1, seed=42):
        self.temperature, self.top_k = temperature, top_k
        self.top_p, self.min_p = top_p, min_p
        self.mirostat, self.tau, self.eta = mirostat, tau, eta
        self.mu = 2.0 * tau
        self.rng = seed or 1

    def next_int(self):
        x = self.rng
        x ^= (x << 13) & 0xFFFFFFFF
        x ^= x >> 17
        x ^= (x << 5) & 0xFFFFFFFF
        self.rng = x
        return x

    def next_real(self):
        return (self.next_int() & 0xFFFFFF) / 16777216.0

    def draw(self, ids, p):
        """Categorical draw over ids, in the order given."""
        total = sum(p[i] for i in ids)
        r = self.next_real() * total
        cum = 0.0
        for i in ids:
            cum += p[i]
            if r < cum:
                return i, total
        return ids[-1], total

    def sample(self, logits):
        n = len(logits)
        if self.temperature <= 0:
            return int(np.argmax(logits))
        if self.temperature != 1.0:
            logits = logits * (1.0 / self.temperature)

        if self.mirostat == 2:
            # Basu et al. 2020, Algorithm 2: drop tokens whose surprise
            # exceeds mu, keeping at least the most probable.
            p = softmax(logits)
            top = int(np.argmax(p))
            keep = [i for i in range(n)
                    if i == top or (p[i] > 0 and -math.log2(p[i]) <= self.mu)]
            pick, total = self.draw(keep, p)
            self.mu -= self.eta * (-math.log2(p[pick] / total) - self.tau)
            return pick

        if self.mirostat == 1:
            # Algorithm 1: estimate the Zipf exponent from the top m
            # tokens, then choose k so the expected surprise is mu.
            p = softmax(logits)
            order = sorted(range(n), key=lambda i: (-p[i], i))
            m = min(n, 100)
            num = den = 0.0
            for i in range(m - 1):
                if not p[order[i + 1]] > 0:
                    break
                t = math.log((i + 2) / (i + 1))
                num += t * math.log(p[order[i]] / p[order[i + 1]])
                den += t * t
            s_hat = num / den
            eps = s_hat - 1.0
            kf = ((eps * 2.0 ** self.mu) / (1.0 - n ** (-eps))) ** (1.0 / s_hat)
            k = 1 if not kf >= 1.0 else n if kf >= n else int(kf)
            pick, total = self.draw(order[:k], p)
            self.mu -= self.eta * (-math.log2(p[pick] / total) - self.tau)
            return pick

        if 0 < self.top_k < n:
            kth = np.sort(logits)[n - self.top_k]
            logits = np.where(logits < kth, -np.inf, logits)
        p = softmax(logits)
        if self.min_p > 0:
            p = np.where(p < p.max() * self.min_p, 0.0, p)
        if 0 < self.top_p < 1:
            order = sorted(range(n), key=lambda i: (-p[i], i))
            cum, nucleus = 0.0, []
            for i in order:
                cum += p[i]
                nucleus.append(i)
                if cum >= self.top_p:
                    break
            return self.draw(nucleus, p)[0]
        return self.draw([i for i in range(n) if p[i] > 0], p)[0]


# -- output -------------------------------------------------------------

def c_str(b):
    out = ""
    for c in b:
        if c == 0x5C or c == 0x22:
            out += "\\" + chr(c)
        elif 32 <= c < 127 and c != 0x3F:
            out += chr(c)
        else:
            out += "\\%03o" % c
    return '"' + out + '"'


def c_ints(v):
    return "{ " + ", ".join(str(int(x)) for x in v) + " }"


def c_dbl(x):
    return "%.17g" % x


def sampler_logits(n=64):
    return np.array([3.0 * math.sin(0.7 * i) for i in range(n)])


def emit(dirname):
    L = []
    w = L.append
    main = Model(os.path.join(dirname, "model.gguf"))
    tied = Model(os.path.join(dirname, "model-tied.gguf"))
    al64 = Model(os.path.join(dirname, "model-align64.gguf"))
    novo = Model(os.path.join(dirname, "model-novocab.gguf"))

    w("/*")
    w(" * Expected values for the llama tests.")
    w(" *")
    w(" * Generated by scripts/llama-reference.py from the fixture model")
    w(" * images; do not edit.  scripts/validate-llama.sh regenerates and")
    w(" * compares this file.  The generator shares no code with the port:")
    w(" * it reads the images with the official gguf package and recomputes")
    w(" * everything in numpy.")
    w(" */")
    w("")
    w("#ifndef _LLAMA_EXPECT_H_")
    w("#define _LLAMA_EXPECT_H_")
    w("")
    w("#include <stdint.h>")
    w("")
    w("/* Size and FNV-1a checksum of each fixture image. */")
    for name, m in (("MAIN", main), ("TIED", tied), ("ALIGN64", al64),
                    ("NOVOCAB", novo)):
        w("#define FXE_%s_SIZE\t%d" % (name, len(m.raw)))
        w("#define FXE_%s_SUM\t0x%08xu" % (name, fnv1a(m.raw)))
    w("")
    w("#define FXE_VOCAB\t%d" % main.vocab)
    w("")

    # Tokenizer vectors.
    chat = (b"<|start_header_id|>system<|end_header_id|>\n\nthe cat<|eot_id|>"
            b"<|start_header_id|>user<|end_header_id|>\n\nhello world<|eot_id|>"
            b"<|start_header_id|>assistant<|end_header_id|>\n\n")
    vectors = [
        (PROMPT, 0), (b"hello world", 0), (b"caf\xc3\xa9", 0),
        (b"\xe6\x97\xa5\xe6\x9c\xac", 0), (b" the", 0), (b"a  b", 0),
        (b"system user assistant", 0), (b"Zebra!", 0), (b"", 0),
        (b"the\nmat\n\n", 0), (b"cat<|eot_id|>sat", 0),
        (b"cat<|eot_id|>sat", 1), (b"<s>the</s>", 1), (chat, 1),
    ]
    enc = [main.encode(t, special=bool(s)) for t, s in vectors]
    w("/* Tokenizer vectors: text, special-token parsing, expected ids")
    w("   (BOS first) and the text they decode back to. */")
    w("#define FXE_TOK_MAX\t%d" % max(len(e) for e in enc))
    w("struct fxe_tok {")
    w("\tconst char *text;")
    w("\tint parse_special;")
    w("\tuint32_t n;")
    w("\tint32_t ids[FXE_TOK_MAX];")
    w("\tconst char *decoded;")
    w("};")
    w("static const struct fxe_tok fxe_toks[] = {")
    for (t, s), e in zip(vectors, enc):
        dec = main.decode(e)
        w("\t{ %s, %d, %d,\n\t  %s,\n\t  %s }," % (c_str(t), s, len(e),
                                                 c_ints(e), c_str(dec)))
    w("};")
    w("")

    # Forward pass.
    prompt = main.encode(PROMPT)
    lg = main.logits(prompt)
    w("/* Prompt %s: logits after each token.  argmax, its" % c_str(PROMPT))
    w("   value, the sum over the vocabulary, and the logits of four")
    w("   probe tokens. */")
    w("#define FXE_PROMPT\t%s" % c_str(PROMPT))
    w("#define FXE_N_PROMPT\t%d" % len(prompt))
    w("static const int32_t fxe_prompt_ids[FXE_N_PROMPT] = %s;" % c_ints(prompt))
    w("static const int32_t fxe_probe_ids[%d] = %s;" % (len(PROBES),
                                                      c_ints(PROBES)))
    w("struct fxe_logits {")
    w("\tint32_t argmax;")
    w("\tdouble max;")
    w("\tdouble sum;")
    w("\tdouble probe[%d];" % len(PROBES))
    w("};")

    def logit_row(row):
        return "\t{ %d, %s, %s,\n\t  { %s } }," % (
            int(np.argmax(row)), c_dbl(row.max()), c_dbl(row.sum()),
            ", ".join(c_dbl(row[i]) for i in PROBES))

    w("static const struct fxe_logits fxe_logits[FXE_N_PROMPT] = {")
    for row in lg:
        w(logit_row(row))
    w("};")
    w("")
    w("/* The same prompt on the other variants: logits after its last")
    w("   token.  The no-vocabulary variant is fed the same ids. */")
    w("static const struct fxe_logits fxe_logits_tied =")
    w(logit_row(tied.logits(prompt)[-1]).rstrip(",").lstrip("\t") + ";")
    w("static const struct fxe_logits fxe_logits_align64 =")
    w(logit_row(al64.logits(prompt)[-1]).rstrip(",").lstrip("\t") + ";")
    w("static const struct fxe_logits fxe_logits_novocab =")
    w(logit_row(novo.logits(prompt)[-1]).rstrip(",").lstrip("\t") + ";")
    w("")

    # Generation.
    def gen(name, comment, model, ids, **cfg):
        s = Sampler(**cfg)
        out = model.generate(ids, s, N_GEN)
        w("/* %s */" % comment)
        w("#define FXE_N_%s\t%d" % (name.upper(), len(out)))
        w("static const int32_t fxe_%s[%d] = %s;" % (name, max(len(out), 1),
                                                    c_ints(out or [0])))
        w("#define FXE_%s_TEXT\t%s" % (name.upper(), c_str(model.decode(out))))
        if cfg.get("mirostat"):
            w("#define FXE_%s_MU\t%s" % (name.upper(), c_dbl(s.mu)))
        w("")

    w("/* Continuations of the prompt, at most %d tokens each. */" % N_GEN)
    w("#define FXE_N_GEN\t%d" % N_GEN)
    w("")
    gen("greedy", "Greedy (temperature 0).", main, prompt, temperature=0.0)
    gen("sampled", "Default sampler, seed 42.", main, prompt)
    gen("plain", "Temperature 1.3 only, seed 7: categorical draw.", main,
        prompt, temperature=1.3, top_k=0, top_p=1.0, min_p=0.0, seed=7)
    gen("mirostat1", "Mirostat v1, seed 42; final mu.", main, prompt,
        mirostat=1)
    gen("mirostat2", "Mirostat v2, seed 42; final mu.", main, prompt,
        mirostat=2)
    gen("tied", "Greedy, tied-output variant.", tied, prompt, temperature=0.0)

    chat_ids = main.encode(chat, special=True)
    w("/* Chat: system \"the cat\", user \"hello world\"; the templated")
    w("   prompt's ids are the last tokenizer vector above. */")
    gen("chat", "Greedy reply.", main, chat_ids, temperature=0.0)

    # Sampler on fixed logits.
    w("/* Sampler alone, on logits[i] = 3 sin(0.7 i), i < 64: sixteen")
    w("   draws per configuration, each from a fresh copy. */")
    w("#define FXE_SAMPLER_N\t64")
    w("#define FXE_SAMPLER_DRAWS\t16")

    def draws(name, **cfg):
        s = Sampler(**cfg)
        out = [s.sample(sampler_logits()) for _ in range(16)]
        w("static const int32_t fxe_draw_%s[16] = %s;" % (name, c_ints(out)))
        if cfg.get("mirostat"):
            w("#define FXE_DRAW_%s_MU\t%s" % (name.upper(), c_dbl(s.mu)))

    draws("default")
    draws("topk", top_k=5, top_p=1.0, min_p=0.0, seed=3)
    draws("topp", top_k=0, top_p=0.5, min_p=0.0, seed=4)
    draws("minp", top_k=0, top_p=1.0, min_p=0.3, seed=5)
    draws("plain", temperature=1.0, top_k=0, top_p=1.0, min_p=0.0, seed=6)
    draws("mirostat1", mirostat=1, tau=3.0, seed=8)
    draws("mirostat2", mirostat=2, tau=3.0, seed=9)
    s = Sampler(seed=1)
    w("/* xorshift32 from seed 1. */")
    w("static const uint32_t fxe_xorshift[8] = { %s };" %
      ", ".join("%du" % s.next_int() for _ in range(8)))
    w("")
    w("#endif /* _LLAMA_EXPECT_H_ */")
    return "\n".join(L) + "\n"


NUM = re.compile(r"-?\d+\.\d+(?:e[-+]?\d+)?|-?\d+e[-+]?\d+")


def same(a, b, tol=1e-9):
    """Text equal, floating-point literals equal to a tolerance."""
    if NUM.sub("#", a) != NUM.sub("#", b):
        return False
    for x, y in zip(NUM.findall(a), NUM.findall(b)):
        x, y = float(x), float(y)
        if abs(x - y) > tol * max(1.0, abs(x), abs(y)):
            return False
    return True


def main():
    if len(sys.argv) not in (2, 4) or (len(sys.argv) == 4
                                       and sys.argv[2] != "--verify"):
        sys.exit(__doc__)
    text = emit(sys.argv[1])
    if len(sys.argv) == 2:
        sys.stdout.write(text)
        return
    with open(sys.argv[3]) as f:
        have = f.read()
    if not same(text, have):
        sys.exit("%s does not match the reference" % sys.argv[3])
    print("%s matches the reference" % sys.argv[3])


if __name__ == "__main__":
    main()
