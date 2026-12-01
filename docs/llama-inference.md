# LLaMA Inference Port

This document records the features ported into c9o-mach from llama.limbo, a
LLaMA inference engine written in Limbo for Inferno, how the port differs
from its source, and how it was verified.

The result is a complete LLaMA 2/3 inference path that runs inside a
freestanding Mach test module: it parses a GGUF model image, tokenizes text,
runs the transformer over quantised weights, samples, and streams the
generated tokens through a Mach port. It needs no libc, no libm, no file
system and no allocator.

## Provenance and Licensing

llama.limbo (github.com/cogpy/llama.limbo) is licensed under the GNU Affero
General Public License version 3. c9o-mach is GPLv2-or-later. The ported
files are translations of the Limbo sources and therefore derivative works,
so they keep the AGPL:

- `tensor.h`, `gguf.h`, `tokenizer.h`, `sampler.h` and `llama.h` each carry
  an AGPL-3.0 notice naming the Limbo file they come from. The license text
  is `tests/include/llama/LICENSE.AGPL-3.0`.
- `lmath.h`, `fixture.h`, `hosted.h`, the two test programs and
  `scripts/llama-reference.py` were written for this port and are
  GPLv2-or-later like the rest of the tree.

The AGPL code is confined to the test harness. A test module is a separate
user program that the kernel boots; nothing under `tests/` is linked into
`gnumach`, so the kernel's license is unaffected. Within a test module the
AGPL headers are combined with GPLv2-or-later and CMU-licensed files, which
GPLv3 section 13 permits when the GPL side is taken at version 3. In the
two llama test binaries each part keeps its own license, and the AGPL's
requirements apply to the combination.

If the AGPL files should instead match the rest of the tree, the llama.limbo
copyright holder can relicense them; that is a change to five file headers.

llama.limbo was read, not run: no Inferno toolchain was available, so
statements below about its behaviour come from its source.

## Ported Features

All of it lives in `tests/include/llama/`, as header-only `static inline`
code in the style of the other feature ports.

| Header | From | Contents |
| --- | --- | --- |
| `tensor.h` | `lib/tensor.b` | Matrix-vector products that decode weights on the fly from F32, F16, BF16, Q4_0, Q4_1, Q5_0, Q5_1 and Q8_0; RMSNorm, softmax, SiLU, element-wise helpers; rotary position embedding; multi-head grouped-query attention over a key/value cache. |
| `gguf.h` | `lib/gguf.b` | GGUF v2/v3 parser: all thirteen metadata value types, arrays, tensor descriptors, data-section alignment. |
| `tokenizer.h` | `lib/tokenizer.b` | Score-based BPE (SentencePiece style) encode and decode, `<0xXX>` byte fallback, U+2581 space handling, BOS/EOS. |
| `sampler.h` | `lib/sampler.b` | xorshift32, greedy, temperature, top-k, min-p, top-p, Mirostat v1 and v2, and the combined sampling pipeline. |
| `llama.h` | `lib/llama.b` | Model loading from GGUF metadata and tensors, the transformer forward pass, text generation, streaming, and the LLaMA 3 chat template. |
| `lmath.h` | new | `sqrt`, `exp`, `log`, `sin`, `cos`, `pow`, `scalbn` over IEEE doubles, accurate to about 2 ulp. Limbo has a `Math` module; a `-nolibc` test module has nothing. |

The forward pass per layer is the LLaMA one: RMSNorm, Q/K/V projections,
RoPE on Q and K, key/value cache update, attention, output projection,
residual; then RMSNorm, the SwiGLU feed-forward block (`down(silu(gate(x)) *
up(x))`), residual. A final RMSNorm and the output projection give the
logits.

### Using it

```c
#include <llama/llama.h>

static double arena_mem[ARENA_BYTES / sizeof(double)];

struct ll_arena arena;
struct ll_model model;
struct ls_config cfg;
struct ls_state sampler;
static uint32_t rank[VOCAB_MAX];
char out[256];

ll_arena_init(&arena, arena_mem, sizeof(arena_mem));
if (ll_open(&model, image, image_size, &arena, 0) != LL_OK)
	/* model.err_name names the offending key or tensor */;

ls_default_config(&cfg);
ls_init(&sampler, &cfg, rank, VOCAB_MAX);
ll_generate(&model, &sampler, "the cat", 7, 32, out, sizeof(out));
```

`ll_stream` takes a callback instead of an output buffer and is called once
per token; `ll_chat` wraps a system and a user message in the LLaMA 3
template first. `ll_forward(model, token, pos)` exposes the bare forward
pass.

The image must stay mapped while the model is in use, because weights and
token text are read from it in place. The arena holds everything else. For
the test model that is 34 KB on i686; for a real model it is dominated by the
key/value cache, `2 * n_layers * context * kv_dim * 8` bytes, which the last
argument of `ll_open` can cap by limiting the context.

## Differences from llama.limbo

### Defects fixed

Each of these would make the Limbo engine produce wrong results on a real
model file. The port follows the external definition instead, and the tests
pin the corrected behaviour.

| Area | llama.limbo | This port |
| --- | --- | --- |
| Q4_0, Q4_1, Q5_0, Q5_1 layout | Byte `j` of a block holds elements `2j` and `2j+1`. | ggml's layout: the low nibbles are elements 0..15, the high nibbles elements 16..31, and bit `i` of the high-bit word belongs to element `i`. Checked against the official `gguf` package's decoder on every supported type. |
| Top-k | Rejected logits are set to 0, which leaves them eligible after softmax and can make them the most likely tokens. | Rejected logits are set to -infinity. |
| Mirostat | Both versions truncate by cumulative probability; v2 moves `mu` in the direction opposite to the paper, and measures surprise in nats. | Both follow Basu et al. (2020): truncation by surprise in bits against `mu`, and `mu -= eta * (observed - tau)`. |
| xorshift32 | Right-shifts a signed int, which is an arithmetic shift in Limbo; the step is then not a bijection. | Unsigned shifts: the published generator, with its full period. |
| Tokenizer units | The text is split into single bytes, so no vocabulary entry containing a non-ASCII character can match, including U+2581 itself. | Split into UTF-8 code points. Malformed sequences fall back to single bytes. |
| Spaces | The text is matched as written, but SentencePiece vocabularies spell a space as U+2581. | `escape_spaces` and `add_space_prefix`, set by the loader when `tokenizer.ggml.model` is `llama`. Off by default, which keeps the Limbo behaviour available. |
| GGUF alignment | The data section is assumed to start at a multiple of 32. | `general.alignment` is honoured, and must be a non-zero power of two. |
| GGUF version 1 | Accepted, but its 32-bit string lengths are read as 64-bit, so parsing goes wrong. | Rejected with `GGUF_E_VERSION`. |
| Unknown weight type | Sized and multiplied as if it were F32. | An error naming the tensor. |
| Categorical sampling | Draws against probabilities that no longer sum to 1 after min-p. | Renormalised. |
| `top_p` of 0 | Documented as "off", implemented as "keep one token". | Off. |

Q8_1 is not ported. No tool writes tensors in it, and the two definitions
that exist disagree on the block size (36 bytes in the Limbo source, 40 in
the `gguf` package).

### Design changes

| Area | llama.limbo | This port | Why |
| --- | --- | --- | --- |
| Model file access | Read from a file descriptor into heap arrays. | Parsed in place from a memory image; strings, arrays and tensor data are pointers into it. | A test module has no file system, and the model arrives as memory. |
| Robustness | No bounds checks; a short or corrupt file is undefined behaviour. | Every read is bounds-checked, counts are checked against the image size before anything is allocated, and every tensor's shape, type and extent is validated at load. | The parser faces untrusted bytes. |
| Memory | Garbage-collected heap. | One caller-provided arena; generation scratch is released on return. | No allocator in the harness. |
| Embedding table | Expanded to float64 at load: 8 bytes per weight. | Left in its stored format; one row is decoded per token. | A 32000 x 4096 table would need 1 GB as float64. |
| Tied output layer | The embedding table is converted to float64 and back to F32 bytes. | The output layer shares the embedding tensor. | Exact, and free. |
| Block decoding | Written out separately in `matvec` and `dequant_row`. | One `lt_dequant_block` used by both. | One place to get the layout right. |
| Ranking | Selection sorts over fresh copies, quadratic for wide nuclei. | A heap over one caller-provided index array, ties broken towards the lower token id. | Linear setup, `k log n` extraction, deterministic. |
| Vocabulary index | Insertion sort, quadratic in the vocabulary. | Heap sort; duplicates resolve to the lowest id. | A 32000-token vocabulary under an emulator. |
| Streaming | Tokens are sent down a Limbo channel. | A callback per token. The model test's callback sends each token through a Mach port. | The closest Mach equivalent of a channel is a port. |
| End of generation | The end-of-sequence token's text is appended to the output. | Generation stops before it, and also at `<|eot_id|>`; `model.stop` says why it ended. | The marker is not part of the answer. |
| Chat template | The template is tokenised as plain text, so `<|eot_id|>` and the header markers become ordinary characters. | `ltk_encode_ex` recognises control tokens spelled in the text; the chat helper uses it. | The template only works if the markers are their control tokens. |
| Temperature with Mirostat | Ignored. | Applied first, as for the other strategies. | Consistent with common practice. |

### Not ported

- **The `llama` command and its REPL** (`appl/llama.b`): they read a model
  path, flags and standard input, none of which a bare test module has.
- **Tensor element types beyond those above**: the K-quants (Q4_K_M and
  relatives), which most published models now use, are not in llama.limbo
  either. A model must be converted to one of the supported types.
- **GPT-2 style BPE** (`tokenizer.ggml.model = gpt2`, used by LLaMA 3):
  llama.limbo names it in a comment but implements only score-based
  merging, as does this port. LLaMA 2, TinyLlama and the tinyllamas story
  models use SentencePiece vocabularies, which this tokenizer handles; of
  those, only a tinyllamas model has actually been run (see Validation).

## Validation

Two test modules, both in `USER_TESTS`:

- `tests/test-llama-core.c` (`make run-llama-core`): the math functions
  against libm's values; every weight type decoded from hand-built blocks,
  including the element order; RoPE, attention and grouped-query attention
  on cases small enough to work by hand; the GGUF parser on a file with
  every value type, at every truncation, and with fifteen kinds of
  malformed field; the tokenizer; each sampler.
- `tests/test-llama-model.c` (`make run-llama-model`): builds a synthetic
  model in memory (2 layers, width 32, 4 heads over 2 key/value heads,
  340-token SentencePiece-shaped vocabulary, every supported weight type
  across its 21 tensors), loads it, and compares tokenization, logits at
  each prompt position, and generation under greedy, top-k/min-p/top-p,
  categorical and Mirostat v1/v2 sampling with expected values. It then
  covers the chat template, a tied-output model, a 64-byte-aligned model, a
  model without tokenizer metadata, 8412 truncated images, seven targeted
  corruptions, arena exhaustion, and token streaming through a Mach port.

### Where the expected values come from

`tests/include/llama/expect.h` is generated by `scripts/llama-reference.py`,
which shares no code with the port:

- it reads the model images with the official `gguf` Python package, which
  also decodes the quantised tensors;
- it recomputes the forward pass in numpy over whole sequences with a causal
  mask, where the port runs token by token over a key/value cache;
- its tokenizer follows llama.cpp's SentencePiece algorithm, a priority
  queue of bigrams, where the port rescans for the best pair;
- its samplers are written from the published algorithms.

The port agrees with it to rounding. The tests allow a relative difference
of 1e-9 on logits, to leave room for other compilers and floating-point
modes; on the host the model test still passes with that bound tightened
to 1e-14, in both x87 and SSE arithmetic. Token sequences must match
exactly.

The reference script is the yardstick for the numbers, so its own fidelity
matters. Its forward pass was additionally run on a real trained model,
`stories260K.gguf` from the tinyllamas family (5 layers, width 64, 512-token
SentencePiece vocabulary): the port and the reference agree on its logits to
2e-14 and on an 80-token greedy continuation, and that continuation of
"Once upon a time" is a coherent children's story. That file is not part of
the repository. No direct comparison against a llama.cpp binary was made.

### Host builds

Both tests also compile as ordinary programs with `-DLLAMA_HOST_TEST`, which
skips only the Mach IPC leg. That made it possible to run them:

- with `-m32` and `-m64`, at `-O0` and `-O2`, warning-free under
  `-Wall -Wextra -Wshadow -Werror`;
- under AddressSanitizer and UndefinedBehaviorSanitizer;
- inside a mutation fuzzer: 80000 randomly corrupted or truncated copies of
  the model image (60000 in a 64-bit build, 20000 in a 32-bit one), each
  loaded and, when the loader accepted it, run through generation and the
  chat helper under the sanitizers, with no finding.

### Scripts

`scripts/validate-llama.sh [build-dir]` runs, in order: the host builds of
both tests; the reference comparison, if python3 with numpy and gguf is
installed; the two QEMU boot tests, if the build directory is configured;
and a check that every ported header carries its license notice.

## Limits

- Arithmetic is scalar double precision, as in Limbo. There is no SIMD and
  no threading, so this is a correctness vehicle and a demonstrator, not a
  fast engine: a model of a few million parameters is practical under QEMU,
  a 7B model is not.
- `printf` in the harness has no floating-point conversions, so the tests
  report mismatches in millionths.
- `lm_sin` and `lm_cos` return NaN for arguments of magnitude 2^30 or more;
  RoPE angles are bounded by the context length, far below that.
