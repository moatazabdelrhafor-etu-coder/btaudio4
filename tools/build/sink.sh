#!/usr/bin/env bash
# Builds the two experimental A2DP-Sink milestone payloads:
#   build/BTAudio4-sinktest-<ver>.bin   Step 2: SBC decode -> sceAudioOut proof
#   build/BTAudio4-sinkprobe-<ver>.bin  Step 3: read-only Sink capability probe
# RAM-only flat payloads for GoldHEN BinLoader (port 9090). No PKG, no AutoRun.
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "$script_dir/common.sh"

bta_init_paths "$script_dir"
bta_init_toolchain
bta_read_version

build="$BTA_ROOT/build/bta-sink"
mkdir -p "$build"

flags=(
    --target=x86_64-pc-freebsd12-elf
    -O2 -fPIE -ffreestanding -fno-builtin -fno-stack-protector
    -mno-red-zone -fno-asynchronous-unwind-tables
    -Wall -Wextra -Werror
)
# Code that can run inside a GoldHEN syscall-11 kernel callback must be
# scalar-only (same rule as tools/build/payload.sh for kernel/ objects).
kflags=("${flags[@]}" -mgeneral-regs-only)

link_flat() { # $1=out.bin  rest=objects
    local out="$1"; shift
    "$BTA_LINKER" --oformat=binary -T "$BTA_ROOT/src/payload/payload.ld" "$@" -o "$out"
}
link_elf() { # $1=out.elf  rest=objects
    local out="$1"; shift
    local pie="$build/$(basename "$out" .elf).pie.elf"
    "$BTA_LINKER" -pie --no-dynamic-linker -z max-page-size=0x4000 -z common-page-size=0x4000 \
        -T "$BTA_ROOT/src/payload/payload.ld" "$@" -o "$pie"
    "$BTA_STRIP" --strip-all -o "$out" "$pie"
}

# ---- Step 2: SBC decode -> sceAudioOut -------------------------------------
"$BTA_CLANG" "${flags[@]}" -I "$build" -c "$BTA_ROOT/src/payload/sink/sink_test.c" -o "$build/sink_test.o"
"$BTA_CLANG" "${flags[@]}" -c "$BTA_ROOT/src/payload/sink/sbcdec.c" -o "$build/sbcdec.o"
link_flat "$BTA_ROOT/build/BTAudio4-sinktest-$BTA_VER.bin" "$build/sink_test.o" "$build/sbcdec.o"
link_elf  "$BTA_ROOT/build/BTAudio4-sinktest-$BTA_VER.elf" "$build/sink_test.o" "$build/sbcdec.o"

# ---- Step 3: read-only Sink capability probe --------------------------------
"$BTA_CLANG" "${kflags[@]}" -c "$BTA_ROOT/src/payload/sink/sink_probe.c" -o "$build/sink_probe.o"
"$BTA_CLANG" "${kflags[@]}" -c "$BTA_ROOT/src/payload/kernel/kresolve.c" -o "$build/kresolve.o"
link_flat "$BTA_ROOT/build/BTAudio4-sinkprobe-$BTA_VER.bin" "$build/sink_probe.o" "$build/kresolve.o"
link_elf  "$BTA_ROOT/build/BTAudio4-sinkprobe-$BTA_VER.elf" "$build/sink_probe.o" "$build/kresolve.o"

echo "Built build/BTAudio4-sinktest-$BTA_VER.{bin,elf} and build/BTAudio4-sinkprobe-$BTA_VER.{bin,elf}"
