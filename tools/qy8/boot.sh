#!/bin/bash
# Ported subset of qy8boot.sh for the packaged app: shells out to qemu-clarion,
# which does board choice, read-only overlays and power-cycle restarts itself.
# Lives at Contents/Resources/boot.sh; finds qemu-clarion next to itself.
#
#   boot.sh --identify CARD NAND
#   boot.sh CARD NAND [--model ze0|me0|ze1] [--board g214|g218] [--read-only 0|1]
#                      [--headless] [--dbgprint FILE] [--verbose]
#                      [--workdir DIR] [--timeout SECS] [--extra "FLAGS"]
#
# Prints a small line protocol the config UI reads: UNIT:, FIRMWARE:, WARN:, WORK:,
# PID:, then READY or FAIL: reason (with LOG: lines of qemu.log tail on failure).
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
CLARION_BIN="$HERE/qemu-clarion"

hexat() { dd if="$1" bs=1 skip="$2" count="$3" 2>/dev/null | xxd -p -c 999 | tr -d '\n'; }

cstr() {
  local hex=$1 out="" b
  while [ ${#hex} -ge 2 ]; do
    b=${hex:0:2}
    [ "$b" = "00" ] && break
    [ "$b" = "ff" ] && break
    out="$out$(printf "\\x$b")"
    hex=${hex:2}
  done
  printf '%s' "$out"
}

NAND_OK=0 NAND_CODE= NAND_QY= NAND_NAV= CARD_NAV=

identify_nand() {
  local nand=$1 prod nk2 app
  prod=$(hexat "$nand" $((0x40000)) 128)
  [ "${prod:0:8}" = "50524f44" ] || return
  NAND_OK=1
  NAND_CODE=${prod:64:8}
  NAND_QY=$(cstr "${prod:128:16}")
  nk2=$(hexat "$nand" $((0xac0000)) 96)
  app=$(cstr "${nk2:44:52}")
  [[ "$app" =~ ^G2[0-9]{2}[A-Z]{4}\.[0-9]{3}$ ]] && NAND_NAV=$app
}

identify_card() {
  local card=$1 nk2 app
  nk2=$(hexat "$card" $((0x04d00000)) 96)
  app=$(cstr "${nk2:44:52}")
  [[ "$app" =~ ^G2[0-9]{2}[A-Z]{4}\.[0-9]{3}$ ]] && CARD_NAV=$app
}

family_label() {
  case "$NAND_QY" in
    QY8202NA) echo "ZE0" ;;
    QY8202PB) echo "ME0" ;;
    QY8602NB|QY8652NB) echo "ZE1" ;;
    QY8600NE) echo "ZE1 US" ;;
    *) case "$NAND_CODE" in 18*) echo "ZE1" ;; *) echo "ZE0" ;; esac ;;
  esac
}

# Bezel panel table, and the per-boot NAND flag below: Nissan-specific, not
# something qemu-clarion's own board=auto (which reads the NK2 build string) covers.
panel_for() {
  PANEL=row
  [ "${NAND_CODE:2:1}" = "1" ] && PANEL=jpn
}

if [ "${1:-}" = "--identify" ]; then
  CARD=$2; NAND=$3
  [ -f "$NAND" ] && identify_nand "$NAND"
  [ -f "$CARD" ] && identify_card "$CARD"
  if [ "$NAND_OK" = 1 ]; then
    panel_for
    KEYS=ROW; [ "$PANEL" = jpn ] && KEYS=JPN
    echo "UNIT: $NAND_QY . $(family_label) . $KEYS keys"
  else
    echo "UNIT: unrecognized NAND (no PROD block)"
  fi
  if [ -x "$CLARION_BIN" ] && [ -f "$NAND" ]; then
    "$CLARION_BIN" --identify "$NAND" | sed -n 's/^firmware: */FIRMWARE: /p'
  fi
  if [ -n "${NAND_NAV:-}" ] && [ -n "${CARD_NAV:-}" ] && [ "$NAND_NAV" != "$CARD_NAV" ]; then
    echo "WARN: card app $CARD_NAV vs NAND app $NAND_NAV - expect a version error"
  fi
  exit 0
fi

CARD=$1; NAND=$2; shift 2 || true
MODEL= BOARD_FORCED= VERBOSE= HEADLESS= DBGPRINT= READONLY=1
WORK="$HOME/Library/Logs/QY8 Emulator/work"
TIMEOUT=240 EXTRA=

while [ $# -gt 0 ]; do
  case "$1" in
    --model) MODEL=$2; shift 2 ;;
    --board) BOARD_FORCED=$2; shift 2 ;;
    --read-only) READONLY=$2; shift 2 ;;
    --verbose) VERBOSE=1; shift ;;
    --headless) HEADLESS=1; shift ;;
    --dbgprint) DBGPRINT=$2; shift 2 ;;
    --workdir) WORK=$2; shift 2 ;;
    --timeout) TIMEOUT=$2; shift 2 ;;
    --extra) EXTRA=$2; shift 2 ;;
    *) shift ;;
  esac
done

# "Extra flags" still carries ~/.config/qy8boot/units-style presets, written for
# the terminal qy8boot.sh's own short flags - not literal qemu arguments. Parse
# the ones that mean something here; anything left over really is a qemu flag.
QEMU_EXTRA=()
if [ -n "$EXTRA" ]; then
  read -ra EXTRA_ARR <<< "$EXTRA"
  j=0
  while [ $j -lt ${#EXTRA_ARR[@]} ]; do
    tok=${EXTRA_ARR[$j]}
    case "$tok" in
      -m) MODEL=${EXTRA_ARR[$((j + 1))]}; j=$((j + 2)) ;;
      -b) BOARD_FORCED=${EXTRA_ARR[$((j + 1))]}; j=$((j + 2)) ;;
      -v) VERBOSE=1; j=$((j + 1)) ;;
      -t) TIMEOUT=${EXTRA_ARR[$((j + 1))]}; j=$((j + 2)) ;;
      -w) WORK=${EXTRA_ARR[$((j + 1))]}; j=$((j + 2)) ;;
      -s | -n) j=$((j + 2)) ;;           # socket and NAND are ours to pick, not a preset's
      -g | -u | -p | -k) j=$((j + 1)) ;; # window/update/screenshot/old-keep: no-op here
      *) QEMU_EXTRA+=("$tok"); j=$((j + 1)) ;;
    esac
  done
fi

[ -f "$CARD" ] || { echo "FAIL: no such card: $CARD"; exit 1; }
[ -f "$NAND" ] || { echo "FAIL: no such NAND: $NAND"; exit 1; }
[ -x "$CLARION_BIN" ] || { echo "FAIL: qemu-clarion missing from the app bundle"; exit 1; }

identify_nand "$NAND"
identify_card "$CARD"
panel_for
KEYS=ROW; [ "$PANEL" = jpn ] && KEYS=JPN
if [ "$NAND_OK" = 1 ]; then
  echo "UNIT: $NAND_QY . $(family_label) . $KEYS keys"
else
  echo "UNIT: unrecognized NAND (no PROD block)"
fi
if [ -n "${NAND_NAV:-}" ] && [ -n "${CARD_NAV:-}" ] && [ "$NAND_NAV" != "$CARD_NAV" ]; then
  echo "WARN: card app $CARD_NAV vs NAND app $NAND_NAV - expect a version error"
fi

mkdir -p "$WORK"
rm -f "$WORK/qemu.log" "$WORK/qemu.pid" "$WORK/qy8.qmp"

# qemu-clarion's --read-only overlays the NOR bytes exactly as given; it has no
# notion of the per-boot VEUP update-request flag. Left set, the unit boots the
# update kernel instead of NK1 and the screen stays black forever, read-only or
# not - so this copy and patch stay ours regardless of the read-only setting.
cp "$NAND" "$WORK/nand.bin"
chmod u+w "$WORK/nand.bin"
printf '\x00\x00' | dd of="$WORK/nand.bin" bs=1 seek=$((0x100010)) conv=notrunc status=none 2>/dev/null

CLARION_ARGS=()
[ "$READONLY" = 1 ] && CLARION_ARGS+=(--read-only)
[ -n "$HEADLESS" ] && CLARION_ARGS+=(--headless)
[ -n "$DBGPRINT" ] && CLARION_ARGS+=(--dbgprint "$DBGPRINT")

SOCK="$WORK/qy8.qmp"
MPROPS="dipsw=1,du-dotclk=33333333,gps=off"
[ -z "$BOARD_FORCED" ] || MPROPS="board=$BOARD_FORCED,$MPROPS"

# A second -M after qemu-clarion's own auto-picked one merges properties into
# the same machine opts rather than replacing it - confirmed by a real boot.
QARGS=(-M "clarion-qy8,$MPROPS"
       -global "clarion-dispmicom.panel=$PANEL"
       -qmp "unix:$SOCK,server=on,wait=off")
[ ${#QEMU_EXTRA[@]} -eq 0 ] || QARGS+=("${QEMU_EXTRA[@]}")

TMPDIR="$WORK" "$CLARION_BIN" "${CLARION_ARGS[@]}" "$WORK/nand.bin" "$CARD" "${QARGS[@]}" \
  >"$WORK/qemu.log" 2>&1 &
PID=$!
echo "$PID" > "$WORK/qemu.pid"
echo "WORK: $WORK"
echo "PID: $PID"

tail_log() { tail -n 15 "$WORK/qemu.log" 2>/dev/null | sed 's/^/LOG: /'; }

# The config UI tails qemu.log itself once it has WORK: - piping it onto this
# same stdout used to share one fd with boot.sh's own protocol lines, and two
# writers racing on one fd garbled lines (a stray "READY" could land stuck to
# the end of an unrelated qemu.log line and go unrecognized). qemu-clarion's
# own -nographic/mon:stdio multiplexing means the guest console lands in
# qemu.log too now, same as the old separate console.log did.

qmp_screendump() {
  printf '{"execute":"qmp_capabilities"}\n{"execute":"human-monitor-command","arguments":{"command-line":"screendump %s -f png"}}\n' "$1" \
    | nc -U -w 3 "$SOCK" >/dev/null 2>&1
}

STATE=
for ((i = 0; i < TIMEOUT; i += 5)); do
  kill -0 "$PID" 2>/dev/null || { STATE=exited; break; }
  L="$WORK/qemu.log"
  if grep -q 'Version Error\|DISCREFUSE' "$L" 2>/dev/null; then STATE=version; break
  elif grep -qi 'launch failed\|NorFlash Load failed' "$L" 2>/dev/null; then STATE=launch; break
  elif grep -q 'Start Verify Check' "$L" 2>/dev/null; then STATE=ready; break
  fi
  sleep 5
done

case "$STATE" in
  version) sleep 5; kill "$PID" 2>/dev/null
    echo "FAIL: the card and the NAND are from different units (version error)"; tail_log; exit 1 ;;
  launch) kill "$PID" 2>/dev/null; echo "FAIL: the NAND failed to launch"; tail_log; exit 1 ;;
  exited) echo "FAIL: qemu exited before the HMI came up"; tail_log; exit 1 ;;
  '') kill "$PID" 2>/dev/null; echo "FAIL: no response after ${TIMEOUT}s"; tail_log; exit 1 ;;
esac

# "Start Verify Check" means the HMI task is up, not that anything is drawn
# yet; confirm with a real screendump the same way qy8boot.sh does. A consent
# dialog is drawn content too and counts as ready, same as any other screen.
REMAIN=$((TIMEOUT - i)); [ "$REMAIN" -gt 30 ] || REMAIN=30
SHOTOK=
for ((j = 0; j < REMAIN; j += 5)); do
  kill -0 "$PID" 2>/dev/null || { echo "FAIL: qemu exited while finishing boot"; tail_log; exit 1; }
  qmp_screendump "$WORK/boot.png"
  SZ=$(stat -f %z "$WORK/boot.png" 2>/dev/null || echo 0)
  [ "$SZ" -gt 3000 ] && { SHOTOK=1; break; }
  sleep 5
done
[ -n "$SHOTOK" ] || { echo "FAIL: screen still blank after ${TIMEOUT}s"; tail_log; exit 1; }
echo "READY"

# stays alive for as long as qemu runs, so the log pane keeps streaming and
# the UI learns the real exit code - whether qemu quit itself or Stop killed it.
# qemu-clarion itself restarts QEMU on a guest power cycle, so a restart no
# longer ends this wait; only a real exit (Stop, a crash, or a quit) does.
wait "$PID"
echo "EXITED: $?"
