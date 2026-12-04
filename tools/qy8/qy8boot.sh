#!/bin/bash
# Boot a QY8 NAND with a card on the upstream qemu-clarion launcher, as qy7boot does for QY7.
#
#   tools/qy8/qy8boot.sh <card.img> [-n nand.bin] [-m ze0|me0|ze1] [-b g214|g218] [-u] [-p] [-g]
#                        [-v] [-k] [-D] [-w workdir] [-s socket] [-t secs] [-G off|on|LAT,LON] [-H] [--dry]
#                        [-M machine-props] [-I unit-id]
#
# The launcher reads the unit from the NAND's PROD block, picks the machine, titles the
# window "MODEL: <unit> - DSW: <n>" and restarts QEMU after a guest power cycle.
# Machine options are upstream defaults (board=auto, dipsw 5); -b forces a board, -m is
# only a label. The bezel table (jpn or row) follows the model code. The card's NK2
# header and DB_INFO.TXT are compared with the NAND; a mismatch is a warning.
# The NAND is copied to the work dir with its VEUP byte cleared (or set by -u, so the
# card's UP slot boots). The card is read-only through the launcher's qcow2 overlays;
# -k boots a writable clone in the work dir instead.
# -g is the window (default, kept for the qy8boot front end); -H headless. -p screendumps
# once the HMI is up and quits. -t is the wait limit (240 s). -D adds the dbgprint plugin
# (<workdir>/dbg.log); off by default since it instruments every translated block.
# -G off (default) runs no GPS model; on puts a fix at QY8_GPS (Reykjavik); LAT,LON sets it.
# -d (drive mode) is gone: qy8sns is replaced upstream by the motion-sensor model.
# -M appends clarion-qy8 machine properties, e.g. -M tcu-id=...,sim-id=...,vin=...
# -I gives the emulated unit its own 12-digit Unit ID (and serial, its last 8 digits): prodid.py
# rewrites both PROD copies of the work-dir NAND and their sums. The source NAND is not touched.
# QY8_BUILD picks another build dir than this checkout's. QY8_QEMU adds raw qemu flags. Guest console and qemu output go to <workdir>/qemu.log.
# --dry prints the launcher command and touches nothing.
set -e

HERE=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
Q=${QY8_BUILD:-$HERE/../../build}/qemu-clarion
B=$HOME/leaf-nand-backups
FAT=~/repos/osm2clarion/tools
T=$HERE

usage() { sed -n '2,25p' "$0"; }

ARGS=(); DRY=
for a in "$@"; do [ "$a" = --dry ] && DRY=1 || ARGS+=("$a"); done
set -- "${ARGS[@]}"

CARD=$1; shift || { usage; exit 1; }
NAND=$B/nand_qy8202na_PATCHED.bin
BOARD=; MODEL=; UPDATE=; SHOT=; VERBOSE=; KEEP=; HEADLESS=; DBG=
GPS=off; MPROPS=; UNITID=
PRODID=${QY8_PRODID:-$( [ -f "$HERE/sim/prodid.py" ] && echo "$HERE/sim/prodid.py" || echo /Volumes/ABM/work/emuid/prodid.py )}
W=~/work-qy8
SOCK=/tmp/qy8.qmp                # QEMU caps a unix path at 104 bytes
LIMIT=240

while getopts 'n:m:b:w:s:t:G:M:I:upgvkdHD' o; do
  case $o in
    n) NAND=$OPTARG ;;
    m) MODEL=$OPTARG ;;
    b) BOARD=$OPTARG ;;
    w) W=$OPTARG ;;
    s) SOCK=$OPTARG ;;
    t) LIMIT=$OPTARG ;;
    G) GPS=$OPTARG ;;
    M) MPROPS=$OPTARG ;;
    I) UNITID=$OPTARG ;;
    u) UPDATE=1 ;;
    p) SHOT=1 ;;
    g) ;;
    v) VERBOSE=1 ;;
    k) KEEP=1 ;;
    d) echo "drive mode needs qy8sns, which upstream replaced with the motion-sensor model" >&2; exit 1 ;;
    H) HEADLESS=1 ;;
    D) DBG=1 ;;
    *) usage; exit 1 ;;
  esac
done
case $MODEL in ''|ze0|me0|ze1) ;; *) echo "unknown model $MODEL (ze0, me0, ze1)" >&2; exit 1 ;; esac
case $BOARD in ''|g214|g218) ;; *) echo "-b takes g214 or g218" >&2; exit 1 ;; esac
if [ -n "$UNITID" ]; then
  [[ $UNITID =~ ^[0-9]{12}$ ]] || { echo "-I takes a 12-digit unit id, e.g. 108299999901" >&2; exit 1; }
  [ -f "$PRODID" ] || { echo "-I needs $PRODID (or set QY8_PRODID)" >&2; exit 1; }
fi

[ -f "$CARD" ] || { echo "no such card: $CARD" >&2; exit 1; }
[ -f "$NAND" ] || { echo "no such nand: $NAND" >&2; exit 1; }
[ -x "$Q" ] || { echo "no launcher at $Q; build the worktree first" >&2; exit 1; }

IDENT=$(python3 -I - "$NAND" "$CARD" "$FAT" <<'EOF'
import re, sys
nand, card, fatdir = sys.argv[1:4]
sys.path.insert(0, fatdir)

def rd(path, off, n):
    with open(path, 'rb') as f:
        f.seek(off); return f.read(n)

def cstr(b):
    return b.split(b'\0')[0].split(b'\xff')[0].decode('latin1')

def nk2hdr(path, off):
    h = rd(path, off, 0x60)
    app = cstr(h[0x16:0x30])
    return (app if re.fullmatch(r'G2\d\d[A-Z]{4}\.\d{3}', app) else ''), cstr(h[0x50:0x60])

prod = rd(nand, 0x40000, 0x80)
if prod[:4] != b'PROD':
    print('unit ?  nand has no PROD block at 0x40000'); sys.exit()
code, qy, serial = prod[0x20:0x24].hex(), cstr(prod[0x40:0x48]), prod[0x50:0x54].hex()
with open(nand, 'rb') as f:
    img = f.read()
vers = {}
for m in re.finditer(rb'(BL1\d|G[12]\d\d|SKINSK\d\d)[A-Z]{4}\.\d{3}', img):
    vers.setdefault(m.group(1)[:2].decode(), m.group(0).decode())
nav, part = nk2hdr(nand, 0xac0000)
family = 'g218' if code.startswith('18') else 'g214'
print(f'unit {qy}  model {code}  NK1 {vers.get("G1", "?")} NK2 {vers.get("G2", "?")}'
      f' skin {vers.get("SK", "?")}  family {family}')
print(f'nand: serial {serial}  bootloader {vers.get("BL", "?")}  nav slot {nav} ({part})')

cnav, cpart = nk2hdr(card, 0x04d00000)
try:
    from fatread import Fat32
    dbinfo = ' '.join(Fat32(card).read('/VER_INFO/DB_INFO.TXT').decode('latin1').split())
except Exception as ex:
    dbinfo = f'unreadable ({ex})'
print(f'card: nav slot {cnav or "none"} ({cpart})  DB_INFO {dbinfo}')
if not cnav:
    print('      no NK2 in the card nav slot: an update card, boot it with -u')
elif cnav != nav:
    print(f'warning: card app {cnav} vs NAND app {nav}: expect Version Error / disc licence refusal')
EOF
)
echo "$IDENT" | sed -n '1p'
[ -z "$VERBOSE" ] || echo "$IDENT" | tail -n +2
echo "$IDENT" | grep '^warning' >&2 || true

# third digit of the model code is 1 on a JPN unit (181...); everything else uses row
MCODE=$(echo "$IDENT" | sed -n 's/.*model \([0-9a-f]\{8\}\).*/\1/p' | head -1)
PANEL=row
[ "${MCODE:2:1}" = 1 ] && PANEL=jpn

M=clarion-qy8${BOARD:+,board=$BOARD}
case $GPS in
  off) M=$M,gps=off ;;
  on) IFS=, read -r GLAT GLON <<< "${QY8_GPS:-64.1466,-21.9426}"; M=$M,gps=on,gps-lat=$GLAT,gps-lon=$GLON ;;
  *,*) M=$M,gps=on,gps-lat=${GPS%,*},gps-lon=${GPS#*,} ;;
  *) echo "-G takes off, on or LAT,LON" >&2; exit 1 ;;
esac

M=$M${MPROPS:+,$MPROPS}

RO=--read-only; SD=$CARD
[ -z "$KEEP" ] || { SD=$W/card.img; RO=; }
CMD=("$Q" ${RO:+$RO} ${HEADLESS:+--headless} ${DBG:+--dbgprint "$W/dbg.log"} "$W/nand.bin" "$SD"
     -M "$M" -global "clarion-dispmicom.panel=$PANEL" -qmp "unix:$SOCK,server=on,wait=off")
# QY8_SCI6=<chardev> attaches HSCIF0, the vehicle micro's link (CAN.dll opens it as SCI6:)
[ -z "$QY8_SCI6" ] || CMD+=(-serial mon:stdio -serial null -serial null -serial null
                           -serial null -serial null -serial "$QY8_SCI6")
[ -z "$QY8_QEMU" ] || { read -r -a XQ <<< "$QY8_QEMU"; CMD+=("${XQ[@]}"); }
if [ -n "$DRY" ]; then
  echo "work $W (nand copied to nand.bin, VEUP ${UPDATE:+set}${UPDATE:-cleared}${UNITID:+, unit id $UNITID})"
  printf '%q ' "${CMD[@]}"; echo
  exit 0
fi

mkdir -p "$W"; rm -f "$SOCK" "$W/qemu.log" "$W/boot.png" "$W/dbg.log"
echo "work $W"
cp "$NAND" "$W/nand.bin"; chmod u+w "$W/nand.bin"
[ "$(xxd -s $((0x100000)) -l 4 -p "$W/nand.bin")" = 56455550 ] || [ -z "$VERBOSE" ] ||
  echo "warning: no VEUP block at 0x100000, update flag left alone" >&2
if [ -n "$UPDATE" ]; then
  printf '\x5a\0' | dd of="$W/nand.bin" bs=1 seek=$((0x100010)) conv=notrunc status=none
else
  printf '\0\0' | dd of="$W/nand.bin" bs=1 seek=$((0x100010)) conv=notrunc status=none
fi
if [ -n "$UNITID" ]; then
  # a failed rewrite must not boot with the source unit's identity
  if ! python3 "$PRODID" "$W/nand.bin" "$W/nand.id.bin" --unit-id "$UNITID" > "$W/prodid.log" 2>&1; then
    cat "$W/prodid.log" >&2; rm -f "$W/nand.bin" "$W/nand.id.bin"; echo "-I: PROD rewrite failed, not booting" >&2; exit 1
  fi
  mv "$W/nand.id.bin" "$W/nand.bin"
  [ -z "$VERBOSE" ] && echo "unit id $UNITID (emulated)" || cat "$W/prodid.log"
fi
if [ -n "$KEEP" ]; then
  cp -c "$CARD" "$W/card.img"; chmod u+w "$W/card.img"
  echo "-k: writable clone $W/card.img"
fi

if [ -n "$VERBOSE" ]; then
  "${CMD[@]}" > >(tee "$W/qemu.log") 2>&1 &
else
  "${CMD[@]}" >"$W/qemu.log" 2>&1 &
fi
PID=$!
echo "$PID" > "$W/qemu.pid"
[ -z "$VERBOSE" ] || echo "pid $PID   panel $PANEL   qmp $SOCK   card $(basename "$CARD")"

shot() {
  python3 "$T/qmp.py" "$SOCK" "screendump $W/boot.png -f png" >/dev/null 2>&1 || return 1
  [ -z "$VERBOSE" ] || echo "screen $W/boot.png"
}
# the launcher restarts QEMU after a guest power cycle, so stop it by PID too
quit() {
  python3 "$T/qmp.py" "$SOCK" quit >/dev/null 2>&1; sleep 2
  for k in $(pgrep -P $PID); do kill $k 2>/dev/null; done
  kill $PID 2>/dev/null || true
}
fail() {
  echo "$1: $2"
  [ -z "$VERBOSE" ] || echo "see $W/qemu.log" >&2
  shot; quit; exit 1
}

# the current launcher no longer copies the guest console to qemu.log, so the log marker can
# be missing; fall back to the screen: the HMI's bottom menu bar is drawn
hmi_drawn() {
  python3 "$T/qmp.py" "$SOCK" "screendump $W/probe.ppm" >/dev/null 2>&1 || return 1
  python3 - "$W/probe.ppm" <<'PY'
import sys
b = open(sys.argv[1], 'rb').read()
parts = b.split(b'\n', 3)
w, h = map(int, parts[1].split()); px = parts[3]
bar = px[(h - 70) * w * 3:]
bright = sum(1 for v in bar[::7] if v > 90)
sys.exit(0 if bright > len(bar[::7]) // 33 else 1)
PY
}
WHAT=HMI; [ -z "$UPDATE" ] || WHAT=updater
[ -z "$VERBOSE" ] || echo -n "waiting for the $WHAT "
L=$W/qemu.log
STATE=
for ((i = 0; i < LIMIT; i += 5)); do
  kill -0 $PID 2>/dev/null || fail exited "qemu exited ($(tail -1 "$L" 2>/dev/null))"
  if grep -aq 'Version Error\|DISCREFUSE' "$L" 2>/dev/null; then
    STATE=version; break
  elif grep -aqi 'launch failed\|NorFlash Load failed' "$L" 2>/dev/null; then
    STATE=launch; break
  elif [ -n "$UPDATE" ] && grep -aq 'Start log' "$L" 2>/dev/null; then
    STATE=ready; break
  elif [ -z "$UPDATE" ] && grep -aq 'Start Verify Check' "$L" 2>/dev/null; then
    STATE=ready; break
  elif [ -z "$UPDATE" ] && [ $i -ge 60 ] && hmi_drawn; then
    STATE=ready; break
  fi
  sleep 5; [ -z "$VERBOSE" ] || echo -n .
done
case $STATE in
  version) sleep 20; fail refused "version mismatch (card vs NAND app)" ;;
  launch) fail exited "launch failed" ;;
  '') fail exited "no HMI after ${LIMIT}s" ;;
esac
for ((; i < LIMIT; i += 10)); do   # the marker lands 25 s or more before anything is drawn
  sleep 10; [ -z "$VERBOSE" ] || echo -n .
  shot >/dev/null && [ "$(stat -f %z "$W/boot.png")" -gt 3000 ] && break
done
[ "$(stat -f %z "$W/boot.png" 2>/dev/null || echo 0)" -gt 3000 ] || fail exited "screen still blank after ${LIMIT}s"
[ -z "$VERBOSE" ] || echo
echo ready
[ -z "$SHOT" ] || { quit; exit 0; }
[ -z "$VERBOSE" ] || cat <<USAGE

  python3 $T/tap.py $SOCK X Y
  python3 $T/qmp.py $SOCK "screendump $W/s.png -f png"
  python3 $T/qmp.py $SOCK quit
USAGE
