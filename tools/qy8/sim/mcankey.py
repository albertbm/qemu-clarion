#!/usr/bin/env python3
"""AZE0 (QY82) bezel keys over M-CAN.

  mcankey.py QMP_SOCK serve CAN_LOG     act as the switch panel: link, acks, config handshake
  mcankey.py QMP_SOCK KEY [HOLD_MS]     press a key (needs serve running)

The panel is M-CAN node 1: it sends on 0x681, the head unit on 0x601. serve follows the head
unit's frames in the emulator's can-log and answers with the machine's can-rx property.
Keys: map menu radio cd aux status ze seekback seekfwd power.
"""
import json, os, re, socket, sys, time

RX, TX = 0x681, 0x601
CODES = {'map': 0x0c, 'menu': 0x44, 'seekback': 0x11, 'seekfwd': 0x12, 'radio': 0x23, 'cd': 0x48,
         'aux': 0x2c, 'status': 0x31, 'ze': 0x4c}
CONFIG_GET, CONFIG_SET, CONFIG_STATUS = b'\x00\x21', b'\x00\x20', b'\x00\x2c'
PUSH_SW, AUDIO_ONOFF = b'\x40\x0d', b'\x20\x0d'
TP = os.environ.get('MCAN_TP', 'sf')    # sf: ISO-TP single frame around marker + data; raw: without


class Qmp:
    """One short connection per command: the QMP socket takes a single client, and serve and a
    key press have to share it."""
    def __init__(self, path): self.path = path

    def cmd(self, name, **args):
        for attempt in range(50):
            s = socket.socket(socket.AF_UNIX); s.settimeout(0.5)
            try:
                s.connect(self.path); f = s.makefile('rw')
                f.readline(); f.write('{"execute":"qmp_capabilities"}\n'); f.flush(); f.readline()
                f.write(json.dumps({'execute': name, 'arguments': args}) + '\n'); f.flush()
                while True:
                    r = json.loads(f.readline())
                    if 'return' in r or 'error' in r: return r
            except (OSError, ValueError):
                time.sleep(0.02)    # the other client has the socket
            finally:
                s.close()
        raise SystemExit('no answer on %s' % self.path)

    def rx(self, data):
        return self.cmd('qom-set', path='/machine', property='can-rx', value='%03x#%s' % (RX, bytes(data).hex()))


def message(payload, marker=0, tp=None):
    """One M-CAN message as a frame. Marker 0 is always taken as new by the head unit."""
    body = bytes([marker]) + bytes(payload)
    return bytes([len(body)]) + body if (tp or TP) == 'sf' else body


def press(sock, key, hold_ms=150, tp=None):
    q = Qmp(sock)
    if key == 'power': return [q.rx(message(AUDIO_ONOFF + b'\x80', tp=tp))]
    if key not in CODES: raise SystemExit('no M-CAN code for %r; keys: %s power (the AZE0 bezel has no back key)' % (key, ' '.join(CODES)))
    out = [q.rx(message(PUSH_SW + bytes([CODES[key] | 0x80]), tp=tp))]
    time.sleep(hold_ms / 1000)
    out.append(q.rx(message(PUSH_SW + bytes([CODES[key]]), tp=tp)))
    return out


def serve(sock, canlog, verbose=True):
    while not os.path.exists(sock) or not os.path.exists(canlog): time.sleep(0.5)
    q = Qmp(sock)
    # CAN.dll keeps M-CAN silent until GPIO port 10 is high; tcu=off leaves it low
    q.cmd('qom-set', path='/machine', property='gpio-port10', value=True)
    pat = re.compile(r'guest_ms=(\d+) direction=TX .*id=0x0*%x .*dlc=(\d+) data=([0-9a-f]+)' % TX)
    say = (lambda *a: print(time.strftime('%H:%M:%S'), *a, flush=True)) if verbose else (lambda *a: None)
    link = bytes.fromhex('f0230a')   # size and timing, copied from the head unit once it speaks
    tp, last_hu, last_hello = None, 0.0, 0.0
    f = open(canlog); f.seek(0, 2)
    while True:
        line = f.readline()
        if not line:
            if os.path.getsize(canlog) < f.tell(): f.seek(0)    # a new boot started the log over
            now = time.time()
            # the head unit drops the link after 2 s of silence; ask for it while it is quiet
            if now - last_hu > 1.5 and now - last_hello > 1.0:
                q.rx(link + b'\x01\x00\x00\x00\x00'); last_hello = now
            time.sleep(0.02); continue
        m = pat.search(line)
        if not m: continue
        d = bytes.fromhex(m.group(3))[:int(m.group(2))]
        kind = d[0] >> 4
        if kind == 0xf:                     # link frame: answer it, that keeps the link up
            if time.time() - last_hu > 5: say('link', d.hex())
            last_hu = time.time(); link = d[:3]
            q.rx(link + b'\x02\x00\x00\x00\x00'); continue
        if kind == 0xe:                     # the head unit's ack of one of our messages
            say('ack ', d.hex()); continue
        say('data', d.hex())
        if tp is None:
            tp = 'sf' if 1 <= d[0] <= 7 and d[2:4] == CONFIG_GET else 'raw'
            say('transport', tp)
        marker, payload = (d[1], d[2:1 + d[0]]) if tp == 'sf' else (d[0], d[1:])
        q.rx(bytes([0xe0, marker]) + b'\xff' * 6)
        if payload[:2] == CONFIG_GET:
            say('config get -> set'); q.rx(message(CONFIG_SET, tp=tp))
        elif payload[:2] == CONFIG_STATUS:
            say('config status: handshake done, keys are live')


if __name__ == '__main__':
    if len(sys.argv) < 3: raise SystemExit(__doc__)
    if sys.argv[2] == 'serve':
        if len(sys.argv) < 4: raise SystemExit(__doc__)
        serve(sys.argv[1], sys.argv[3])
    else:
        print(press(sys.argv[1], sys.argv[2], int(sys.argv[3]) if len(sys.argv) > 3 else 150))
