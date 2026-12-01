#!/bin/bash
# Validate the llama.limbo feature port: the tensor operations, GGUF
# parser, tokenizer, samplers and model code under tests/include/llama.
#
# Usage: ./scripts/validate-llama.sh [build-dir]
#
# Steps:
#   1. Build both tests as host programs, warnings as errors, and run
#      them.  This needs only a C compiler.
#   2. Regenerate the expected values with the independent numpy
#      reference and compare them with the committed header.  Skipped
#      when python3 lacks numpy or gguf.
#   3. Boot both tests under QEMU and require the testlib success
#      marker.  Skipped when the build directory is not configured.
#   4. Confirm every ported header carries its license notice.
#
# Steps 2 and 3 are skipped with a warning rather than failed, so the
# script is useful on a machine without the cross toolchain.  Set
# LLAMA_VALIDATE_STRICT=1 to turn a skip into a failure.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(dirname "$SCRIPT_DIR")"

GREEN='\033[0;32m'
RED='\033[0;31m'
YELLOW='\033[1;33m'
NC='\033[0m'

log()   { echo -e "${GREEN}[INFO]${NC} $1"; }
warn()  { echo -e "${YELLOW}[WARN]${NC} $1"; }
error() { echo -e "${RED}[ERROR]${NC} $1"; }

BUILD_DIR="${1:-build-i686}"
STRICT="${LLAMA_VALIDATE_STRICT:-0}"
SUCCESS_MARKER="gnumach-test-success-and-reboot"
HOST_CC="${HOST_CC:-cc}"
LLAMA_INC="tests/include/llama"

cd "$PROJECT_ROOT"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

skip() {
    if [ "$STRICT" = "1" ]; then
        error "$1 (LLAMA_VALIDATE_STRICT=1)"
        exit 1
    fi
    warn "$1"
}

# Build one test for the host and run it.  $1 = test name, $2 = extra
# compiler flags, $3 = label.
host_one() {
    local name="$1" flags="$2" label="$3"
    local bin="$WORK/${name}-${label}"

    # shellcheck disable=SC2086
    if ! "$HOST_CC" $flags -std=gnu11 -Wall -Wextra -Wshadow -Werror \
            -DLLAMA_HOST_TEST -Itests/include \
            -o "$bin" "tests/test-${name}.c" 2> "$WORK/cc.log"; then
        error "Host build of test-${name} (${label}) failed."
        head -40 "$WORK/cc.log"
        exit 1
    fi
    if ! "$bin" > "$WORK/run.log" 2>&1; then
        error "Host run of test-${name} (${label}) failed."
        tail -20 "$WORK/run.log"
        exit 1
    fi
    log "test-${name} (${label}): $(tail -1 "$WORK/run.log")"
}

log "Step 1/4: host builds"
for t in llama-core llama-model; do
    host_one "$t" "-O0" "native-O0"
    host_one "$t" "-O2" "native-O2"
done
# A 32-bit build exercises x87 arithmetic and 32-bit size_t, as on i686
# Mach.  Not every host has the multilib runtime.
if echo 'int main(void){return 0;}' \
        | "$HOST_CC" -m32 -x c - -o "$WORK/m32" 2> /dev/null; then
    for t in llama-core llama-model; do
        host_one "$t" "-m32 -O2" "m32-O2"
    done
else
    warn "No 32-bit host runtime; skipping the -m32 host builds."
fi

log "Step 2/4: independent reference"
if python3 -c 'import numpy, gguf' 2> /dev/null; then
    mkdir "$WORK/images"
    "$WORK/llama-model-native-O2" --dump "$WORK/images"
    if ! python3 scripts/llama-reference.py "$WORK/images" \
            --verify "$LLAMA_INC/expect.h"; then
        error "$LLAMA_INC/expect.h disagrees with the reference."
        error "If the fixture changed on purpose, regenerate it:"
        error "  python3 scripts/llama-reference.py DIR > $LLAMA_INC/expect.h"
        exit 1
    fi
else
    skip "python3 with numpy and gguf not found; reference check skipped."
fi

log "Step 3/4: QEMU boot tests"
if [ -d "$BUILD_DIR" ] && [ -f "$BUILD_DIR/Makefile" ]; then
    for t in llama-core llama-model; do
        log "Compiling tests/module-${t}"
        if ! make -C "$BUILD_DIR" "tests/module-${t}" > "$WORK/make.log" 2>&1; then
            error "Compilation of tests/module-${t} failed."
            tail -30 "$WORK/make.log"
            exit 1
        fi
        log "Booting run-${t} under QEMU"
        timeout 600 make -C "$BUILD_DIR" "run-${t}" > "$WORK/qemu.log" 2>&1 || true
        if ! grep -a -q "$SUCCESS_MARKER" "$WORK/qemu.log"; then
            error "run-${t} did not produce '${SUCCESS_MARKER}'."
            tail -40 "$WORK/qemu.log"
            exit 1
        fi
        # The console ends lines with CR LF and starts them with CR.
        tr -d '\r' < "$WORK/qemu.log" | grep -a -E "^llama" || true
        log "run-${t} passed."
    done
else
    skip "Build directory '$BUILD_DIR' is not configured; QEMU tests skipped."
fi

log "Step 4/4: license notices"
for f in tensor.h gguf.h tokenizer.h sampler.h llama.h; do
    if ! grep -q "GNU Affero General Public License" "$LLAMA_INC/$f" \
            || ! grep -q "llama.limbo" "$LLAMA_INC/$f"; then
        error "$LLAMA_INC/$f is missing its AGPL notice or provenance."
        exit 1
    fi
done
if ! grep -q "GNU AFFERO GENERAL PUBLIC LICENSE" "$LLAMA_INC/LICENSE.AGPL-3.0"; then
    error "$LLAMA_INC/LICENSE.AGPL-3.0 is missing or not the AGPL text."
    exit 1
fi
for f in lmath.h fixture.h hosted.h; do
    if ! grep -q "GNU General Public License" "$LLAMA_INC/$f"; then
        error "$LLAMA_INC/$f is missing its GPL notice."
        exit 1
    fi
done
log "Ported headers carry the AGPL notice; new files carry the GPL notice."

log "All llama port validations passed."
