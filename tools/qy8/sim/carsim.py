#!/usr/bin/env python3
"""carsim.py: play the Leaf's vehicle CAN to an emulated QY8 head unit.

The head unit gets vehicle CAN (V-CAN) from a sub CPU on serial SCI6 (HSCIF0), not from
the SoC's CAN controller. carsim is that sub CPU: it answers the handshake, records which
IDs CAN.dll registers and sends those frames at their periods from a small car model.
Ignition, reverse and wheel speed are board inputs, set over QMP.

  QY8_SCI6=unix:/tmp/sci6.sock,server=on,wait=off qy8boot qy8602nb iceland -H
  carsim.py --soc 65 --range 120 --ready --gear D --mode drive --speed 50
"""
import argparse, json, os, socket, sys, threading, time

DLE, STX, ETX, ACK, NAK = 0x10, 0x02, 0x03, 0x06, 0x15
GEAR = {'P': 0x08, 'R': 0x10, 'N': 0x18, 'D': 0x20, 'B': 0x38}
# sub-CPU version block: code 0x24, version byte, 4 bytes, 12 bytes of name (CAN.dll only stores it)
VERSION = bytes([0x24, 0x01, 0x20, 0x14, 0x01, 0x01]) + b'CARSIMSCPU01'


class Car:
    def __init__(self, a):
        self.soc = float(a.soc)
        self.max_gids = a.max_gids
        self.gids = a.gids if a.gids is not None else round(self.max_gids * self.soc / 100)
        self.range_km = float(a.range)
        self.range_on = not a.no_range
        self.soh = a.soh
        self.plugged = a.plugged or a.mode == 'charge'
        self.charging = a.mode == 'charge'
        self.ready = a.ready or a.mode == 'drive'
        self.gear = a.gear
        self.speed = float(a.speed)
        self.odo = float(a.odo)
        self.temp = a.temp
        self.mode = a.mode
        self.km_per_soc = self.range_km / self.soc if self.soc > 0 else 1.5
        self.cnt = [0.0, 0.0, 0.0, 0.0]     # 0x510 counters: motor, A/C, other, other2 (Wh / step, see power())
        self.fixed_kw = a.power
        self.target = float(a.speed)
        self.cycle = a.cycle
        self.t = 0.0
        self.kw = 0.0                       # motor power, + drive, - regen
        self.aux_kw = a.aux_kw
        self.other_kw = a.other_kw
        if a.mode == 'drive': self.speed = 0.0
        self.lock = threading.Lock()

    def power(self, v_ms, acc):
        # road load of a 1600 kg car plus inertia; drive 90 %, regen 60 %, limits are the gauge's (-30..100 kW)
        f = 0.012 * 1600 * 9.81 + 0.42 * v_ms ** 2 + 1600 * acc
        w = f * v_ms / 1000
        w = w / 0.9 if w > 0 else w * 0.6
        return max(-30.0, min(100.0, w))

    def step(self, dt):
        with self.lock:
            self.t += dt
            driving = self.mode == 'drive' and self.ready and self.gear in 'DBR'
            if driving:
                tgt = self.target
                if self.cycle > 0 and int(self.t / (self.cycle / 2)) % 2 == 1: tgt = self.target * 0.3
                old = self.speed
                dv = max(-1.0 * dt, min(1.5 * dt, (tgt - old) / 3.6))   # 1.5 m/s2 up, 1 down (km/h = 3.6 * m/s)
                self.speed = old + dv * 3.6
                acc = dv / dt if dt > 0 else 0.0
                self.kw = self.power(self.speed / 3.6, acc)
                km = self.speed * dt / 3600
                self.odo += km
            else:
                self.kw = 0.0
            if self.fixed_kw is not None and self.ready and self.mode != 'charge':
                self.kw = self.fixed_kw
            if self.ready or self.charging:
                # counters in Wh over their weights: motor 0.02 Wh, A/C and other 0.2 Wh per step (PLAUSIBLE)
                if self.kw > 0: self.cnt[0] += self.kw * 1000 * dt / 3600 / 0.02
                self.cnt[1] += self.aux_kw * 1000 * dt / 3600 / 0.2
                self.cnt[2] += self.other_kw * 1000 * dt / 3600 / 0.2
                self.cnt[3] += self.other_kw * 1000 * dt / 3600 / 0.2
            if driving:
                self.soc = max(0.0, self.soc - km / self.km_per_soc)
            elif self.mode == 'charge':
                self.soc = min(100.0, self.soc + dt * 0.02)
            if self.mode in ('drive', 'charge'):
                self.gids = round(self.max_gids * self.soc / 100)
                self.range_km = self.soc * self.km_per_soc

    # Frame builders. Bit positions are the ones Vehicle.exe's parsers read (RESULT.md).
    def f_5bc(self, n):
        mx = n % 4 >= 2                     # two frames of remaining, two of full capacity
        g = self.max_gids if mx else self.gids
        return bytes([g >> 2 & 0xff, (g & 3) << 6, 0, self.temp + 40 & 0xff,
                      self.soh << 1 & 0xff, 0x10 if mx else 0, 0, 0])

    def f_5b3(self, n):
        g = self.gids & 0x3ff
        cap = min(255, round(self.soc * 2.4))
        return bytes([self.temp + 40 & 0xff, self.soh << 1 & 0xff, 0xff, 0xe0 | cap >> 6,
                      (cap & 0x3f) << 2 | g >> 8, g & 0xff, 0, 0])

    def f_50d(self, n):
        return bytes([round(self.soc) & 0xff, 0, 0, 0, 0, 0, 0, 0])

    def f_5a9(self, n):
        if not self.range_on:
            return bytes([0xff] * 7 + [0xfe])
        # distance to empty. G214 reads only the 10-bit field at b5..b7 (NaviDTE); G218 also takes
        # an 11-bit km field at b1..b2 (reach distance to Navi, 0x7ff = invalid) and a 9-bit one at b0..b1.
        # b7 bit 7 with b6 bit 0 is a flag that must be 0, or the probe never forwards the frame
        r = min(0x3fe, round(self.range_km))
        r9 = min(0x1fe, r)
        r11 = min(500, r)
        return bytes([r9 >> 1, (r9 & 1) << 7 | 0x40 | r11 >> 5, (r11 & 0x1f) << 3 | 7, 0xff, 0xff,
                      0xf8 | r >> 7, (r & 0x7f) << 1, 0x00])

    def f_2de(self, n):
        if not self.range_on:
            return bytes(8)
        # driving range for Navi (VCAN DrvCom event 5, msg 0x803): b6,b7 big endian, 0.1 km
        r = min(5000, round(self.range_km * 10))
        return bytes([0, 0, 0, 0, 0, 0, r >> 8, r & 0xff])

    def f_510(self, n):
        # counters: b0 wraps at 255 (0xff invalid), b1>>3 at 31, b2>>4 and b2&0xf at 15 (PLAUSIBLE units)
        # power fields, seen on the Energy Usage gauges: climate (b3&0x7e)>>1 at 0.2 kW, other b4>>3 at 0.1 kW
        m, ac, oh, o2 = (int(c) for c in self.cnt)
        cl = min(0x3e, round(self.aux_kw / 0.2)); ot = min(0x1e, round(self.other_kw / 0.1))
        return bytes([m % 255, (ac % 31) << 3, (oh % 15) << 4 | o2 % 15, cl << 1, ot << 3, 0, 0, 0])

    def f_260(self, n):
        # 12 bit, zero at 2000, drive above (20 steps/kW), regen below (66.7 steps/kW), 4000 is the top
        # the gauge scales each half to its own end: 2000 steps = 100 kW drive, 2000 steps = 30 kW regen
        kw = max(-30.0, min(100.0, self.kw))
        raw = round(2000 + (20 * kw if kw >= 0 else 2000 / 30 * kw))
        return bytes([0, 0, raw >> 4, (raw & 0xf) << 4, 0, 0, 0, 0])

    def f_280(self, n):
        v = round(self.speed * 100) if self.ready else 0
        return bytes([0, 0, 0, 0, v >> 8 & 0xff, v & 0xff, 0, 0])

    def f_355(self, n):
        v = round(self.speed * 100) if self.ready else 0
        return bytes([v >> 8 & 0xff, v & 0xff, v >> 8 & 0xff, v & 0xff, 0x00, 0, 0x40, 0])

    def f_5c5(self, n):
        o = int(self.odo) & 0xffffff
        return bytes([0x40, o >> 16, o >> 8 & 0xff, o & 0xff, 0, 0, 0, 0])

    def f_421(self, n):
        return bytes([GEAR[self.gear], 0, 0])

    def f_60d(self, n):
        return bytes([0, 0x06 if self.ready else 0x00, 0, 0, 0, 0, 0, 0])

    def f_50a(self, n):
        return bytes([0, 0x10 if self.ready or self.charging else 0, 0, 0, 0, 0, 0, 0])

    def zero(self, n):
        return bytes(8)


# id: (period ms, builder name). Periods are the car's, floored at 100 ms to keep the link light.
FRAMES = {
    0x50a: (100, 'f_50a'), 0x60d: (100, 'f_60d'), 0x421: (100, 'f_421'),
    0x280: (100, 'f_280'), 0x355: (100, 'f_355'), 0x5c5: (100, 'f_5c5'),
    0x50d: (100, 'f_50d'), 0x510: (100, 'f_510'), 0x5bc: (100, 'f_5bc'),
    0x5b3: (500, 'f_5b3'), 0x5a9: (500, 'f_5a9'),
    0x54a: (100, 'zero'), 0x54b: (100, 'zero'), 0x5e3: (500, 'zero'), 0x260: (100, 'f_260'),
    0x2de: (100, 'f_2de'), 0x625: (100, 'zero'), 0x481: (100, 'zero'), 0x5f9: (500, 'zero'),
}


def frame(body):
    out = bytearray([DLE, STX]); bcc = 0
    for v in body:
        out.append(v); bcc ^= v
        if v == DLE: out.append(v); bcc ^= v
    out += bytes([DLE, ETX]); bcc ^= DLE ^ ETX
    out.append(bcc)
    return bytes(out)


class Link:
    """DLE-framed link to CAN.dll. One frame at a time, each waits for the guest's DLE ACK."""

    def __init__(self, path, log, only=None):
        self.path, self.log, self.only = path, log, only
        self.sock = None
        self.acked = threading.Event()
        self.wlock = threading.Lock()
        self.registered = {}
        self.connected = False
        self.t0 = time.time()
        self.stats = {'tx': 0, 'ack': 0, 'nak': 0, 'noack': 0}

    def say(self, *a):
        print('%8.2f' % (time.time() - self.t0), *a, file=self.log, flush=True)

    def connect(self):
        while True:
            try:
                s = socket.socket(socket.AF_UNIX); s.connect(self.path); self.sock = s
                self.say('link up', self.path); return
            except OSError:
                time.sleep(0.5)

    def raw(self, b):
        with self.wlock:
            try: self.sock.sendall(b)
            except OSError: pass

    def send(self, body, wait=0.2):
        self.acked.clear()
        self.raw(frame(body)); self.stats['tx'] += 1
        ok = self.acked.wait(wait)
        if not ok: self.stats['noack'] += 1
        return ok

    def reader(self):
        st, body, bcc = 0, bytearray(), 0
        while True:
            try: d = self.sock.recv(4096)
            except OSError: d = b''
            if not d:
                self.say('link down'); self.connected = False; self.connect(); continue
            for b in d:
                if st == 0:
                    st = 1 if b == DLE else 0
                elif st == 1:
                    if b == STX: body, bcc, st = bytearray(), 0, 2
                    elif b == ACK: self.stats['ack'] += 1; self.acked.set(); st = 0
                    elif b == NAK: self.stats['nak'] += 1; self.acked.set(); st = 0
                    elif b != DLE: st = 0
                elif st == 2:
                    bcc ^= b
                    if b == DLE: st = 3
                    else: body.append(b)
                elif st == 3:
                    bcc ^= b
                    if b == DLE: body.append(b); st = 2
                    elif b == ETX: st = 4
                    else: st = 0
                elif st == 4:
                    if b == bcc:
                        self.raw(bytes([DLE, ACK])); self.guest(bytes(body))
                    else:
                        self.raw(bytes([DLE, NAK])); self.say('bad bcc', body.hex())
                    st = 0

    def guest(self, b):
        """a frame from CAN.dll; replies go out on a thread so the reader keeps seeing ACKs"""
        if not b: return
        c = b[0]
        if c != 0x51 or len(b) < 5: self.say('hu', b.hex())
        r = None
        if c == 0x23:
            r = VERSION; self.connected = False
        elif c == 0x41 and len(b) >= 7:
            cid = b[5] << 8 | b[6]
            self.registered[cid] = b[1:].hex()
            r = bytes([0x41]) + b[1:5] + bytes([0, b[5], b[6]])
        elif c & 0xf0 == 0x40 and len(b) >= 7:
            r = bytes([c]) + b[1:5] + bytes([0, b[5], b[6]])
        elif c & 0xf0 == 0x50 and len(b) >= 3:
            if len(b) >= 5: self.say('hu tx %03x#%s' % (b[3] << 8 | b[4], b[5:].hex()))
            r = bytes([c, b[1], b[2]])
        if r is not None:
            threading.Thread(target=self.reply, args=(r, c), daemon=True).start()

    def reply(self, r, c):
        ok = self.send(r)
        if c == 0x23:
            # no DLE ACK means the guest never read our bytes (HSCIF0 receive in the emulator)
            self.connected = ok
            self.say('version sent,', 'acked' if ok else 'NOT acked: the head unit is not reading SCI6')

    def can(self, cid, data):
        self.send(bytes([0x65, cid >> 8, cid & 0xff, 1, len(data)]) + data)


def qmp(path, props):
    """set /machine properties; one short connection so other tools can use the socket"""
    try:
        s = socket.socket(socket.AF_UNIX); s.settimeout(3); s.connect(path); f = s.makefile('rw')
        f.readline(); f.write('{"execute":"qmp_capabilities"}\n'); f.flush(); f.readline()
        out = {}
        for k, v in props.items():
            f.write(json.dumps({'execute': 'qom-set', 'arguments': {'path': '/machine', 'property': k, 'value': v}}) + '\n')
            f.flush()
            while True:
                r = json.loads(f.readline())
                if 'return' in r or 'error' in r: out[k] = r.get('error', {}).get('desc', 'ok'); break
        s.close(); return out
    except (OSError, ValueError) as e:
        return {'qmp': str(e)}


def replay_file(car, path):
    """static frames in the emulator's can-replay format (reaches the M-CAN controller only)"""
    with open(path, 'w') as f:
        f.write('# carsim static frames. V-CAN frames need the SCI6 link; this file is for reference\n')
        for cid, (per, name) in sorted(FRAMES.items()):
            f.write('%d %03x#%s\n' % (per, cid, getattr(car, name)(0).hex()))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--unit', default='qy8602nb')
    p.add_argument('--sci6', default='/tmp/sci6.sock', help='unix socket of the HSCIF0 chardev')
    p.add_argument('--qmp', help='QMP socket, default /tmp/<unit>.qmp')
    p.add_argument('--no-qmp', action='store_true')
    p.add_argument('--soc', type=float, default=65)
    p.add_argument('--gids', type=int)
    p.add_argument('--max-gids', type=int, default=281)
    p.add_argument('--soh', type=int, default=90)
    p.add_argument('--range', type=float, default=120, help='km')
    p.add_argument('--no-range', action='store_true', help='send the range frames (0x5a9, 0x2de) as invalid')
    p.add_argument('--plugged', action='store_true')
    p.add_argument('--ready-file', help='ready (IGN on) while this file exists, so a run can start with IGN off')
    p.add_argument('--ready', action='store_true')
    p.add_argument('--gear', default='P', choices=list(GEAR))
    p.add_argument('--speed', type=float, default=0, help='km/h')
    p.add_argument('--odo', type=float, default=45000, help='km')
    p.add_argument('--temp', type=int, default=10, help='battery temperature, C')
    p.add_argument('--mode', default='static', choices=['static', 'drive', 'charge'])
    p.add_argument('--power', type=float, help='fixed motor power in kW, + drive, - regen (-30..100)')
    p.add_argument('--cycle', type=float, default=0, help='drive mode: alternate speed and 30 %% of it every N/2 s')
    p.add_argument('--aux-kw', type=float, default=0.0, help='climate control kW (0x510 gauge field and counter)')
    p.add_argument('--other-kw', type=float, default=0.3, help='other loads kW (0x510 gauge field and counters)')
    p.add_argument('--only', help='comma list of hex IDs to send, default all registered')
    p.add_argument('--all', action='store_true', help='send every known ID, registered or not')
    p.add_argument('--replay', help='also write the static frames as a can-replay file')
    p.add_argument('--log', default='-')
    p.add_argument('--linked', action='store_true',
                   help='the handshake is already done (carsim restarted under a running head unit)')
    p.add_argument('--seconds', type=float, default=0, help='stop after this long, 0 = run on')
    p.add_argument('--key', help='send an AZE0 bezel key as an M-CAN frame over QMP can-rx and exit (map, menu, radio, cd, aux, status, ze, seekback, seekfwd, power)')
    a = p.parse_args()
    if a.key:
        import mcankey
        print(mcankey.press(a.qmp or '/tmp/%s.qmp' % a.unit, a.key)); return
    log = sys.stdout if a.log == '-' else open(a.log, 'a')
    car = Car(a)
    if a.replay: replay_file(car, a.replay)
    only = {int(x, 16) for x in a.only.split(',')} if a.only else None
    link = Link(a.sci6, log, only)
    link.connect()
    if a.linked: link.connected = True
    threading.Thread(target=link.reader, daemon=True).start()
    qpath = a.qmp or '/tmp/%s.qmp' % a.unit
    last_q = None; q_retry = 0
    due = {cid: 0.0 for cid in FRAMES}; n = {cid: 0 for cid in FRAMES}
    t_prev = time.time(); t_stat = t_prev; t_end = t_prev + a.seconds if a.seconds else None
    while t_end is None or time.time() < t_end:
        now = time.time(); car.step(now - t_prev); t_prev = now
        if a.ready_file: car.ready = os.path.exists(a.ready_file)
        if not a.no_qmp:
            q = {'ignition': bool(car.ready or car.charging), 'reverse': car.gear == 'R',
                 'speed-kmh': int(round(car.speed)) if car.ready and car.mode == 'drive' else 0}
            if q != last_q and now >= q_retry:
                r = qmp(qpath, q)
                if all(v == 'ok' for v in r.values()): last_q = q; link.say('qmp', q)
                else: q_retry = now + 5; link.say('qmp failed', r)
        if link.connected:
            for cid, (per, name) in FRAMES.items():
                if now < due[cid]: continue
                if only is not None and cid not in only: continue
                if not a.all and cid not in link.registered: continue
                link.can(cid, getattr(car, name)(n[cid])); n[cid] += 1
                due[cid] = now + per / 1000
        if now - t_stat > 10:
            t_stat = now
            link.say('soc %.1f gids %d range %.0f km odo %.1f kw %.1f v %.0f  %s  registered %s' % (
                car.soc, car.gids, car.range_km, car.odo, car.kw, car.speed, link.stats,
                ' '.join('%03x' % c for c in sorted(link.registered))))
        time.sleep(0.01)


if __name__ == '__main__':
    main()
