#!/usr/bin/env bash
# Generate RecompiledFuncs/ from your own Road Rash 64 (USA) ROM with N64Recomp.
#
#   N64RECOMP=/path/to/N64Recomp tools/generate.sh
#
# The ROM must be at ./roadrash64.z64 (big-endian .z64). Nothing generated here may be
# redistributed: it is the game's code translated to C.
set -euo pipefail

cd "$(dirname "$0")/.."

ROM="roadrash64.z64"
EXPECTED_SHA1="87727a298f583ec8325f5655088ff21e37b335b2"
N64RECOMP="${N64RECOMP:-N64Recomp}"

if [ ! -f "$ROM" ]; then
    echo "error: $ROM not found. Copy your Road Rash 64 (USA) .z64 ROM to the repo root as $ROM." >&2
    exit 1
fi

sha1="$(sha1sum "$ROM" | cut -d' ' -f1)"
if [ "$sha1" != "$EXPECTED_SHA1" ]; then
    echo "error: $ROM has SHA-1 $sha1, expected $EXPECTED_SHA1 (Road Rash 64 (USA), .z64 byte order)." >&2
    exit 1
fi

if ! command -v "$N64RECOMP" >/dev/null 2>&1 && [ ! -x "$N64RECOMP" ]; then
    echo "error: N64Recomp not found. Build it from https://github.com/N64Recomp/N64Recomp and set N64RECOMP=/path/to/N64Recomp." >&2
    exit 1
fi

rm -rf RecompiledFuncs
mkdir -p RecompiledFuncs
"$N64RECOMP" rr64_dc.toml

# Every Dreamcast hook from rr64_dc.toml must have landed in the output.
expected_hooks="$(grep -c '^\[\[patches.hook\]\]' rr64_dc.toml)"
found_hooks="$(grep -hcE 'pause_self|rr64_stage|rr64_alloc_trace|rr64_frame_probe|dc_syn_|dc_cheat_' RecompiledFuncs/*.c | awk '{s += $1} END {print s}')"
echo "Generated $(ls RecompiledFuncs | wc -l) files; hook lines found: $found_hooks (hooks configured: $expected_hooks)."
if [ "$found_hooks" -lt "$expected_hooks" ]; then
    echo "error: some hooks are missing from the generated code." >&2
    exit 1
fi
