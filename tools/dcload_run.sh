#!/usr/bin/env bash
# Send the last build to a Dreamcast running dc-load-ip and stay attached: the game's console
# output (printf) is shown here and saved to dcload_console.log, and the ROM is served over the
# network as /pc/roadrash64.z64 (the port tries /cd first, then /pc).
#
#   tools/dcload_run.sh <dreamcast-ip> [elf]
#
# Needs kos-tool (https://github.com/andressbarajas/kos-tool, host tool + its dc-load-ip.cdi
# booted on the console; works with the BBA and W5500 adapters). Set KOS_TOOL=/path/to/kos-tool
# if it is not on PATH. Do not use CD redirection (-i): KOS reads file data by DMA straight from
# the drive, which bypasses the redirected BIOS calls.
# Run tools/build.sh first (the ROM is taken from build/disc/data/).
set -euo pipefail

cd "$(dirname "$0")/.."
DC_IP="${1:-${DC_IP:-}}"
if [ -z "$DC_IP" ]; then
    echo "usage: $0 <dreamcast-ip>   (the IP shown on the dc-load-ip screen)" >&2
    exit 1
fi
ELF="${2:-roadrash64_stripped.elf}"
ROMDIR="build/disc/data"
TOOL="${KOS_TOOL:-kos-tool}"

for f in "$ELF" "$ROMDIR/roadrash64.z64"; do
    [ -f "$f" ] || { echo "missing $f: run tools/build.sh first" >&2; exit 1; }
done
# A kos-tool left attached from an earlier run keeps the console busy.
pkill -x kos-tool 2>/dev/null && sleep 1 || true

echo "Sending $ELF to $DC_IP, /pc = $ROMDIR"
stdbuf -oL -eL "$TOOL" -t "$DC_IP" -m "$ROMDIR" -x "$ELF" 2>&1 | tee dcload_console.log
