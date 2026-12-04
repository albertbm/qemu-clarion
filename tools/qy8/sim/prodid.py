#!/usr/bin/env python3
"""Give an emulator NAND copy its own serial and Unit ID.

    prodid.py IN OUT --unit-id 1082XXXXXXXX [--serial NNNNNNNN]
    prodid.py IN --show

Writes OUT as a copy of IN with the serial (PROD+0x50) and Unit ID (PROD+0x140)
changed in both PROD copies and both 16-bit sums redone. Nothing else changes.
The serial defaults to the last 8 digits of the Unit ID.
For emulator work copies only. IN is never written.
"""
import argparse
import os
import shutil
import struct
import sys

COPIES = (0x40000, 0x48000)
TAGS = (b'PROD\xff', b'PROD2')
SUM_OFF = 0x4310            # LE16 byte sum of 0..0x430f
SERIAL = (0x50, 4)
UNIT_ID = (0x140, 6)
# 15 data bytes, then their sum mod 256
ROW_CHECKS = (0x110, 0x120, 0x2b0, 0x42c0, 0x42d0, 0x42e0, 0x42f0, 0x4300)
PROTECTED = ('/Volumes/ABM/nand', '/Volumes/ABM/originals', os.path.expanduser('~/leaf-nand-backups'))


def die(msg):
    sys.exit(f'prodid: {msg}')


def bcd(digits, what, n):
    if len(digits) != n or not digits.isdigit():
        die(f'{what} must be {n} decimal digits, got {digits!r}')
    return bytes.fromhex(digits)


def describe(img, base):
    p = img[base:base + SUM_OFF + 2]
    stored = struct.unpack_from('<H', p, SUM_OFF)[0]
    calc = sum(p[:SUM_OFF]) & 0xffff
    rows = all(sum(p[r:r + 15]) & 0xff == p[r + 15] for r in ROW_CHECKS)
    return {
        'tag': p[:5],
        'model': p[0x40:0x48].split(b'\xff')[0].decode('latin1'),
        'serial': p[0x50:0x54].hex(),
        'unit_id': p[0x140:0x146].hex(),
        'pin': p[0x60:0x64].hex(),
        'immo': p[0xa0:0xa4].hex(),
        'stored': stored, 'calc': calc, 'rows': rows,
    }


def show(label, img):
    ok = True
    for base, tag in zip(COPIES, TAGS):
        d = describe(img, base)
        good = d['tag'] == tag and d['stored'] == d['calc'] and d['rows']
        ok &= good
        print(f"{label} {base:#07x} {d['model']}  serial {d['serial']}  "
              f"unit id {d['unit_id'][:4]}-{d['unit_id'][4:]}  "
              f"sum {d['stored']:04x} (calc {d['calc']:04x})  rows {'ok' if d['rows'] else 'BAD'}  "
              f"{'OK' if good else 'BAD'}")
    return ok


def protected(path):
    real = os.path.realpath(path)
    return any(real == p or real.startswith(p + os.sep)
               for p in map(os.path.realpath, PROTECTED))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('inp', metavar='IN')
    ap.add_argument('out', metavar='OUT', nargs='?')
    ap.add_argument('--unit-id', help='12 digits, e.g. 108299999901')
    ap.add_argument('--serial', help='8 digits; default is the last 8 of the Unit ID')
    ap.add_argument('--show', action='store_true', help='print the PROD fields of IN and exit')
    a = ap.parse_args()

    with open(a.inp, 'rb') as f:
        img = bytearray(f.read())
    if len(img) < COPIES[1] + SUM_OFF + 2:
        die(f'{a.inp} is too small to hold both PROD copies')
    for base, tag in zip(COPIES, TAGS):
        if img[base:base + 5] != tag:
            die(f'no {tag[:5]!r} at {base:#x}: not a QY8 NAND')

    if a.show:
        sys.exit(0 if show('prod', img) else 1)
    if not a.out or not a.unit_id:
        ap.error('OUT and --unit-id are required')

    uid = bcd(a.unit_id.replace('-', ''), 'unit id', 12)
    serial = bcd(a.serial or uid.hex()[4:], 'serial', 8)

    if protected(a.out):
        die(f'refusing to write under a dump directory: {a.out}')
    if os.path.exists(a.out) and os.path.samefile(a.inp, a.out):
        die('OUT is the same file as IN')
    if os.path.realpath(a.inp) == os.path.realpath(a.out):
        die('OUT is the same file as IN')

    if not show('before', img):
        die('the input PROD block does not pass its own checks; not touching it')
    keep = [bytes(img[b:b + SUM_OFF]) for b in COPIES]

    for base in COPIES:
        img[base + SERIAL[0]:base + SERIAL[0] + SERIAL[1]] = serial
        img[base + UNIT_ID[0]:base + UNIT_ID[0] + UNIT_ID[1]] = uid
        struct.pack_into('<H', img, base + SUM_OFF, sum(img[base:base + SUM_OFF]) & 0xffff)

    # only the two fields may differ from the input
    allowed = set(range(SERIAL[0], sum(SERIAL))) | set(range(UNIT_ID[0], sum(UNIT_ID)))
    for base, old in zip(COPIES, keep):
        changed = {i for i in range(SUM_OFF) if img[base + i] != old[i]}
        if not changed <= allowed:
            die('internal error: a byte outside the serial and Unit ID changed')

    tmp = a.out + '.prodid-tmp'
    with open(tmp, 'wb') as f:
        f.write(img)
    shutil.copymode(a.inp, tmp)
    os.chmod(tmp, os.stat(tmp).st_mode | 0o200)
    os.replace(tmp, a.out)

    if not show('after ', img):
        die('internal error: output fails its checks')
    d = describe(img, COPIES[0])
    print(f"kept: SD PIN {d['pin']}  IMMO {d['immo']}  model {d['model']}   wrote {a.out}")


if __name__ == '__main__':
    main()
