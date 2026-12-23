#!/usr/bin/env bash
# Make the ISO of the game's session with a dummy file in front, so the CDI takes about 700 MB.
# The game then sits on the outer edge of the disc, where the GD-ROM drive reads faster, with all
# its files close to each other.
#
#   tools/fill_cd.sh <volume> <IP.BIN> <disc data dir> <out.iso> [CDI size in MB, 0 = no dummy]
#
# 700 MB of CDI end at about 72 minutes of the disc, so they fit 74 and 80 minute CD-Rs.
set -euo pipefail
VOL="$1"; IP="$2"; DATA="$3"; ISO="$4"; MB="${5:-700}"
MK() { mkisofs -quiet -C 0,11702 -V "$VOL" -G "$IP" -r -J -l "$@" -o "$ISO" "$DATA"; }

rm -f "$DATA/0.0"
MK
[ "$MB" != 0 ] || exit 0

# A CDI sector takes 2336 bytes on file and 2048 in the ISO.
WANT=$((MB * 1048576 / 2336))
HAVE=$(($(stat -c %s "$ISO") / 2048))
[ "$WANT" -gt $((HAVE + 100)) ] || exit 0
truncate -s $(((WANT - HAVE - 100) * 2048)) "$DATA/0.0"
SORT="$(mktemp)"
D="${DATA%/}"
{   # the higher the number, the closer to the start of the disc
    echo "$D/0.0 1000"
    echo "$D/1ST_READ.BIN 900"
    for f in "$D"/*.z64; do echo "$f 800"; done
    if [ -f "$D/music.bin" ]; then echo "$D/music.bin 700"; fi
} > "$SORT"
MK -sort "$SORT"
rm -f "$SORT" "$DATA/0.0"
