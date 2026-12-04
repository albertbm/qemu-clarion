#!/usr/bin/env python3
"""Set SYS_CNF items in a copy of a QY8 NAND dump.

usage: confset.py IN.bin OUT.bin [--set-mark] 0x1b=01 0x0b=00 ...
       confset.py IN.bin                 (list every item)

--set-mark writes CMPL on a factory-reset input, as SYS_CNF_write does.

Values are hex bytes of the item's exact length. Both record copies get the
value, both checksums are redone, and the CMPL mark is left in place.
"""
import os, struct, sys

CONF, DATA, REC = 0xe0000, 0x11c4, 0x11cc
PROTECTED = ('/Volumes/ABM/nand/', '/Volumes/ABM/originals/')

# id: (record offset, length, Consult label, allowed byte values or None, value names)
# Offsets from SYS_INF.dll, labels and value lists from the G218 Consult.exe table.
# G214 has the same table minus Camera System value 4.
ITEMS = {
    0x00: (0x0000, 1, 'Vehicle-Body shape', None, {}),
    0x01: (0x0002, 2, 'VehicleType', None, {}),
    0x02: (0x0004, 1, 'Destination', [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18], {0: 'JPN', 1: 'US', 2: 'CAN', 3: 'EUR', 4: 'PRC', 5: 'GCC', 6: 'RUS', 7: 'ASR', 8: 'KOR', 9: 'TWN', 10: 'SAF', 11: 'MEX', 12: 'TKY', 13: 'THI', 14: 'HKG', 15: 'ASIA', 16: 'MED', 17: 'INDIA', 18: 'LAM'}),
    0x03: (0x0005, 1, 'Steering position LHD/RHD', [0, 1], {0: 'LHD', 1: 'RHD'}),
    0x04: (0x0006, 1, 'CAN generation', [0, 1], {0: '3 Generation', 1: '5 Generation'}),
    0x05: (0x0007, 1, 'STRG-SW', [0, 1, 2, 3, 4, 5], {0: 'M-CAN type', 1: 'Navi w VR', 2: 'D52E type', 3: 'Navi w/o VR type', 4: 'NON Navi VR type', 5: 'NON Navi w/o VR type'}),
    0x06: (0x0008, 1, 'HVAC', [0, 1, 2, 3, 4, 5, 6], {0: 'None', 1: '06IT Single temp with no operation', 2: '06IT dual temp with no operation', 3: '08IT dual temp with operation', 4: '08IT dual temp with no operation', 5: 'IT Gen5 Twin Display', 6: 'EV X12G'}),
    0x07: (0x0009, 1, 'NAVI', [0, 1], {0: 'Navi', 1: 'Non-Navi'}),
    0x08: (0x000a, 1, 'TCU', [0, 1], {0: 'without or 廉価TCU', 1: 'with'}),
    0x09: (0x000b, 1, 'Background color', [0, 1, 2, 3, 4], {0: 'Infiniti 2Display', 1: 'Infiniti 1Display', 2: 'Nissan 2Display', 3: 'Nissan 1Display', 4: 'EV'}),
    0x0a: (0x000c, 1, 'Opening animation', [0, 1, 2, 3, 4, 5], {0: 'Infiniti w/ Telema', 1: 'Infiniti w/o Telema', 2: 'Nissan w/ Telema', 3: 'Nissan w/o Telema', 4: 'EV w/ Telema', 5: 'EV w/o Telema'}),
    0x0b: (0x000d, 1, 'Clock display', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x0c: (0x000e, 1, 'Bluetooth', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x0d: (0x000f, 1, 'TPMS Information', [0, 1, 2, 3], {0: 'OFF', 1: 'ON (without EUR Regulation)', 2: 'ON (with EUR Regulation)', 3: 'OFF'}),
    0x0e: (0x0010, 1, 'Offroad Information', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x0f: (0x0011, 1, 'Anti-theft', [0, 1], {0: 'without', 1: 'with'}),
    0x10: (0x0012, 1, 'Roof gang control', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x11: (0x0013, 1, 'I-KEY gang control', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x12: (0x0014, 1, 'Digital Assistant', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x13: (0x0015, 1, 'Voice recognition', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x14: (0x0016, 1, 'Download APP', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x15: (0x0017, 1, 'TSM Function', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x16: (0x0018, 1, 'Multi Function Meter', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x17: (0x0019, 1, 'Driver Assistance', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x18: (0x001a, 1, 'Average fuel consumption display', [0, 1, 2, 3], {0: 'Bar graph(DCU calcurates)', 1: 'Numeric number(DCU calcurates)', 2: 'Bar graph from V-CAN', 3: 'Numeric number from V-CAN'}),
    0x19: (0x001b, 1, 'Maintenance information', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x1a: (0x001c, 1, 'Vehicle Setting', [0, 1], {0: 'without', 1: 'with'}),
    0x1b: (0x001d, 1, 'ECO Operation diagnosis (ECO Score) function', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x1c: (0x001e, 1, 'fuel consumption information', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x1d: (0x001f, 1, 'DiagOnCan Block Size', [0, 1], {0: 'BS0', 1: 'BS1'}),
    0x1e: (0x0020, 1, 'Gas / HEV / EV / Diesel', [0, 1, 2, 3], {0: 'Gasoline', 1: 'HEV', 2: 'EV', 3: 'Diesel'}),
    0x1f: (0x0021, 1, 'Engine type', [0, 1], {0: 'Nissan engine', 1: 'Daimler engine'}),
    0x20: (0x0022, 1, 'Display counterturn', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x21: (0x0023, 1, 'HEV', [0, 1, 2, 3, 4, 5], {0: 'OFF', 1: 'FF type', 2: 'FR type', 3: 'FF + 4WD type', 4: 'FR + 4WD type', 5: '4WD'}),
    0x22: (0x0024, 1, 'Body-shape for only HEV', [0, 1, 2, 3], {0: 'default', 1: 'Sedan', 2: 'SUV', 3: 'Wagon'}),
    0x23: (0x0026, 2, 'Curb weight', None, {}),
    0x24: (0x0028, 1, 'Displacement', None, {}),
    0x25: (0x002a, 2, 'Front project area', None, {}),
    0x26: (0x002c, 2, 'Cd number', None, {}),
    0x27: (0x002e, 2, 'Motor efficiency', None, {}),
    0x28: (0x0030, 2, 'Reducer efficiency', None, {}),
    0x29: (0x0032, 3, 'Maintenance information default number', [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63], {}),
    0x2a: (0x0035, 1, 'Unit(distance / speed / fuel consumption) default number', [0, 1, 2, 3, 4], {0: 'Default', 1: 'km/l (km/kwh)グループ', 2: 'MPG(US) (miles/kwh)グループ', 3: 'I/100km (kmh/100km)グループ', 4: 'MPG(UK) (mile/kwh)グループ'}),
    0x2b: (0x0036, 1, 'Temperature unit default number', [0, 1, 2], {0: '°C', 1: 'F', 2: 'Default'}),
    0x2c: (0x0037, 1, 'TPMS unit default number', [0, 1, 2, 3, 4], {0: 'psi', 1: 'kPa', 2: 'bar', 3: 'kgf/cm2', 4: 'Defafult'}),
    0x2d: (0x0038, 1, 'SXM& HD-radio function determination', None, {}),
    0x2e: (0x0039, 1, 'P-HEV', [0, 1], {0: 'without', 1: 'with'}),
    0x2f: (0x003a, 1, 'Traffic Sign Recognition', [0, 1], {0: 'without', 1: 'with'}),
    0x30: (0x003b, 1, 'CMF1', [0, 1], {0: 'without', 1: 'with'}),
    0x31: (0x003c, 15, 'DCU setting', None, {}),
    0x32: (0x00f0, 1, 'Camera System', [0, 1, 2, 3, 4], {0: 'None or AVM ph3', 1: 'Rear camera', 2: 'Rear + Side camera', 3: 'Low-Price AVM or any camera system with Affordable_ITS', 4: 'FAP + AVM'}),
    0x33: (0x00f1, 1, 'Anticipatory line', [0, 1, 2], {0: 'wihtout', 1: 'with (without SBW)', 2: 'with (with SBW)'}),
    0x34: (0x00f2, 1, 'USA regulation compliance', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x35: (0x00f3, 1, 'AT, MT', [0, 1], {0: 'AT or CVT', 1: 'MT'}),
    0x36: (0x00f4, 1, 'Sonar SW display', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x37: (0x00f5, 1, 'Sonar type', [0, 1, 2], {0: 'None', 1: 'FR+RR Sonar', 2: 'RR Sonar'}),
    0x38: (0x00f6, 1, 'Sonar setting on Navi screen', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x39: (0x00f7, 84, 'Parameter of anticipatory line/ Steering gear radio', None, {}),
    0x3a: (0x014b, 400, 'Parameter of lens', None, {}),
    0x3b: (0x0410, 1, 'Audio amp type', [0, 1, 2, 3], {0: '5.1ch AMP', 1: '4ch AMP', 2: '160W', 3: '2ch'}),
    0x3c: (0x0411, 1, 'Antenna information 1', [0, 1], {0: 'Active', 1: 'Passive'}),
    0x3d: (0x0412, 1, 'Antenna information 2', [0, 1], {0: 'Diver', 1: 'Non-Diver'}),
    0x3e: (0x0413, 1, '2EQ or Audio Pilot', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x3f: (0x0414, 1, 'AM EQ', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x40: (0x0415, 1, 'AM loud setting', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x41: (0x0416, 1, 'EQ/Loud setting for HD-AM', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x42: (0x0417, 1, 'EQ/Loud setting for HD-FM', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x43: (0x0418, 1, 'Handsfree volume', [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15], {0: '-10dB', 1: '-9dB', 2: '-8dB', 3: '-7dB', 4: '-6dB', 5: '-5dB', 6: '-4dB', 7: '-3dB', 8: '-2dB', 9: '-1dB', 10: '0dB', 11: '+1dB', 12: '+2dB', 13: '+3dB', 14: '+4dB', 15: '+5dB'}),
    0x44: (0x0419, 1, 'Sonar volume', [0, 1, 2, 3, 4, 5, 6], {0: '-3dB', 1: '-2dB', 2: '-1dB', 3: '0dB', 4: '+1dB', 5: '+2dB', 6: '+3dB'}),
    0x45: (0x041a, 1, 'Region code', [0, 1, 2, 3, 4, 5], {0: 'Region Code1', 1: 'Region Code2', 2: 'Region Code3', 3: 'Region Code4', 4: 'Region Code5', 5: 'Region Code6'}),
    0x46: (0x041b, 1, 'DAB function', [0, 1], {0: 'OFF', 1: 'ON'}),
    0x47: (0x041c, 1497, 'EQ data', None, {}),
    0x48: (0x0be0, 550, 'Parameter of hands free', None, {}),
    0x49: (0x0e06, 22, 'Name used when searching NCG2k2 for pairing', None, {}),
    0x4a: (0x0e1c, 22, 'Name used when searching NCG2k2 for pairing(PRC)', None, {}),
    0x4b: (0x0fc8, 4, 'S2 Apps[1]', None, {}),
    0x4c: (0x0fcc, 4, 'S2 Apps[2]', None, {}),
    0x4d: (0x0fd0, 4, 'S2 Apps[3]', None, {}),
    0x4e: (0x0fd4, 4, 'S2 Apps[4]', None, {}),
    0x4f: (0x0fd8, 4, 'S2 Apps[5]', None, {}),
    0x50: (0x0fdc, 4, 'S2 Apps[6]', None, {}),
    0x51: (0x0fe0, 4, 'S2 Apps[7]', None, {}),
    0x52: (0x0fe4, 4, 'S2 Apps[8]', None, {}),
    0x53: (0x0fe8, 4, 'S2 Apps[9]', None, {}),
    0x54: (0x0fec, 4, 'S2 Apps[10]', None, {}),
    0x55: (0x0ff0, 4, 'S2 Apps[11]', None, {}),
    0x56: (0x0ff4, 4, 'S2 Apps[12]', None, {}),
    0x57: (0x0ff8, 4, 'S2 Apps[13]', None, {}),
    0x58: (0x0ffc, 4, 'S2 Apps[14]', None, {}),
    0x59: (0x1000, 4, 'S2 Apps[15]', None, {}),
    0x5a: (0x1004, 4, 'S2 Apps[16]', None, {}),
    0x5b: (0x1008, 4, 'S2 Apps[17]', None, {}),
    0x5c: (0x100c, 4, 'S2 Apps[18]', None, {}),
    0x5d: (0x1010, 4, 'S2 Apps[19]', None, {}),
    0x5e: (0x1014, 4, 'S2 Apps[20]', None, {}),
    0x5f: (0x1018, 4, 'S2 Apps[21]', None, {}),
    0x60: (0x101c, 4, 'S2 Apps[22]', None, {}),
    0x61: (0x1020, 4, 'S2 Apps[23]', None, {}),
    0x62: (0x1024, 4, 'S2 Apps[24]', None, {}),
    0x63: (0x1028, 4, 'S2 Apps[25]', None, {}),
    0x64: (0x102c, 4, 'S2 Apps[26]', None, {}),
    0x65: (0x1030, 4, 'S2 Apps[27]', None, {}),
    0x66: (0x1034, 4, 'S2 Apps[28]', None, {}),
    0x67: (0x1038, 4, 'S2 Apps[29]', None, {}),
    0x68: (0x103c, 4, 'S2 Apps[30]', None, {}),
    0x69: (0x1040, 4, 'S2 Apps[31]', None, {}),
    0x6a: (0x1044, 4, 'S2 Apps[32]', None, {}),
    0x6b: (0x1048, 4, 'S2 Apps[33]', None, {}),
    0x6c: (0x104c, 4, 'S2 Apps[34]', None, {}),
    0x6d: (0x1050, 4, 'S2 Apps[35]', None, {}),
    0x6e: (0x1054, 4, 'S2 Apps[36]', None, {}),
    0x6f: (0x1058, 4, 'S2 Apps[37]', None, {}),
    0x70: (0x105c, 4, 'S2 Apps[38]', None, {}),
    0x71: (0x1060, 4, 'S2 Apps[39]', None, {}),
    0x72: (0x1064, 4, 'S2 Apps[40]', None, {}),
    0x73: (0x1068, 4, 'S2 Apps[41]', None, {}),
    0x74: (0x106c, 4, 'S2 Apps[42]', None, {}),
    0x75: (0x1070, 4, 'S2 Apps[43]', None, {}),
    0x76: (0x1074, 4, 'S2 Apps[44]', None, {}),
    0x77: (0x1078, 4, 'S2 Apps[45]', None, {}),
    0x78: (0x107c, 4, 'S2 Apps[46]', None, {}),
    0x79: (0x1080, 4, 'S2 Apps[47]', None, {}),
    0x7a: (0x1084, 4, 'S2 Apps[48]', None, {}),
    0x7b: (0x1088, 4, 'S2 Apps[49]', None, {}),
    0x7c: (0x108c, 4, 'S2 Apps[50]', None, {}),
    0x7d: (0x1090, 4, 'S2 Apps[51]', None, {}),
    0x7e: (0x1094, 4, 'S2 Apps[52]', None, {}),
    0x7f: (0x1098, 4, 'S2 Apps[53]', None, {}),
    0x80: (0x109c, 4, 'S2 Apps[54]', None, {}),
    0x81: (0x10a0, 4, 'S2 Apps[55]', None, {}),
    0x82: (0x10a4, 4, 'S2 Apps[56]', None, {}),
    0x83: (0x10a8, 4, 'S2 Apps[57]', None, {}),
    0x84: (0x10ac, 4, 'S2 Apps[58]', None, {}),
    0x85: (0x10b0, 4, 'S2 Apps[59]', None, {}),
    0x86: (0x10b4, 4, 'S2 Apps[60]', None, {}),
    0x87: (0x11bc, 5, 'Part number', None, {}),
}


def csum(b):
    # 32-bit word sum with end-around carry
    s = 0
    for (w,) in struct.iter_unpack('<I', b):
        s += w
        if s > 0xffffffff:
            s = (s & 0xffffffff) + 1
    return s


def die(msg):
    sys.exit('confset: ' + msg)


def show(item, raw):
    names = ITEMS[item][4]
    if len(raw) == 1 and raw[0] in names:
        return '%s (%s)' % (raw.hex(), names[raw[0]])
    return raw.hex() if len(raw) <= 24 else '%s.. (%d bytes)' % (raw[:8].hex(), len(raw))


def check_records(d, need_mark=True):
    if d[CONF:CONF + 4] != b'CONF':
        die('no CONF block at 0x%x' % CONF)
    for k in (0, 1):
        r = CONF + 0x10 + k * REC
        if need_mark and d[r + DATA + 4:r + REC] != b'CMPL':
            die('copy %d has no CMPL mark, the unit would load defaults; use --set-mark' % k)
        if csum(d[r:r + DATA]) != struct.unpack_from('<I', d, r + DATA)[0]:
            die('copy %d checksum is bad in the input' % k)


def parse(arg):
    try:
        k, v = arg.split('=', 1)
        item, val = int(k, 16), bytes.fromhex(v)
    except ValueError:
        die('bad argument %r, want 0xID=HEX' % arg)
    if item not in ITEMS:
        die('no item 0x%02x' % item)
    off, ln, label, allowed, _ = ITEMS[item]
    if len(val) != ln:
        die('item 0x%02x (%s) is %d byte(s), got %d' % (item, label, ln, len(val)))
    if allowed is not None and any(b not in allowed for b in val):
        die('item 0x%02x (%s): %s is not in the Consult list %s'
            % (item, label, val.hex(), ' '.join('%02x' % a for a in allowed)))
    return item, val


def safe_out(src, dst):
    real = os.path.realpath(dst)
    if any((real + '/').startswith(p) or real.startswith(p) for p in PROTECTED):
        die('will not write under ' + ' or '.join(PROTECTED))
    if os.path.exists(dst):
        if os.path.samefile(src, dst):
            die('output is the input')
        die('output exists: ' + dst)
    if real == os.path.realpath(src):
        die('output is the input')


def main(argv):
    if len(argv) == 2:
        d = open(argv[1], 'rb').read()
        check_records(d, False)
        r = CONF + 0x10
        for item, (off, ln, label, _, _) in ITEMS.items():
            print('0x%02x %-34.34s %s' % (item, label, show(item, d[r + off:r + off + ln])))
        return
    if len(argv) < 4:
        die(__doc__.split('\n\n')[1])
    src, dst = argv[1], argv[2]
    set_mark = '--set-mark' in argv
    sets = [parse(a) for a in argv[3:] if a != '--set-mark']
    safe_out(src, dst)
    d = bytearray(open(src, 'rb').read())
    check_records(d, not set_mark)
    if d[CONF + 0x10:CONF + 0x10 + REC] != d[CONF + 0x10 + REC:CONF + 0x10 + 2 * REC]:
        die('the two record copies differ in the input')
    for item, val in sets:
        off, ln, label, _, _ = ITEMS[item]
        for k in (0, 1):
            r = CONF + 0x10 + k * REC
            old = bytes(d[r + off:r + off + ln])
            d[r + off:r + off + ln] = val
        print('0x%02x %-34.34s %s -> %s' % (item, label, show(item, old), show(item, val)))
    for k in (0, 1):
        r = CONF + 0x10 + k * REC
        old = struct.unpack_from('<I', d, r + DATA)[0]
        d[r + DATA + 4:r + REC] = b'CMPL'
        struct.pack_into('<I', d, r + DATA, csum(d[r:r + DATA]))
        print('copy %d sum %08x -> %08x, mark %s' % (k, old, struct.unpack_from('<I', d, r + DATA)[0],
                                                     d[r + DATA + 4:r + REC].decode()))
    with open(dst, 'xb') as f:
        f.write(d)
    print('wrote', dst)


if __name__ == '__main__':
    main(sys.argv)
