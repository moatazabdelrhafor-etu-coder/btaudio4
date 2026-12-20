#!/usr/bin/env bash
# Host-side validation: build the payload SBC decoder together with the
# BlueZ libsbc reference (sandbox only) and run the bit-exactness matrix.
# Also regenerates src/payload/sink/test_sbc.h (embedded PS4 test vector).
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
ref="${SBCLIB:-/home/user/sbc-1.5}"
out="$root/build/bta-sink"
mkdir -p "$out"

gcc -O2 -Wall -Wextra \
    -I "$ref/sbc" \
    -o "$out/tvec_gen" \
    "$root/tools/sink/tvec_gen.c" \
    "$root/src/payload/sink/sbcdec.c" \
    "$ref/sbc/sbc.c" \
    "$ref/sbc/sbc_primitives.c" \
    "$ref/sbc/sbc_primitives_mmx.c" \
    "$ref/sbc/sbc_primitives_sse.c" \
    -msse2 -lm

cd "$root"
"$out/tvec_gen"
