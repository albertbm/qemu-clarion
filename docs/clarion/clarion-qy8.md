# The `clarion-qy8` machine: reference

Details of the `clarion-qy8` machine (QY86xx and QY82xx units): running
the emulator directly, machine properties, serial ports, pointer input,
diagnostics and the MIRROR renderer. For building and the everyday way to
run a unit, see the [README](../../README.rst); the `qemu-clarion` launcher
described there builds the command lines shown here for you.

## 1. Supplying the flash image and running

The machine has no kernel loader. It takes one raw image of the board's
NOR flash (chip select 0, exactly 64 MiB, no OOB data), maps it at
physical address 0 and starts the CPU from the reset vector. The image is
not parsed in any way. There are two ways to pass it, and exactly one of
them must be given:

| Option | Flash model | Guest writes |
|---|---|---|
| `-drive if=pflash,format=raw,file=IMAGE` | a real NOR chip (`cfi.pflash02`): the guest can read the ID, erase sectors and program words | go into `IMAGE` and survive a restart |
| `-bios IMAGE` | read-only ROM | are not possible; `IMAGE` is never modified |

With `-drive`, work on a copy, because the guest does write to flash:

```sh
cp my-image.bin flash-rw.bin

build-release/qemu-system-arm -M clarion-qy8 \
    -drive if=pflash,format=raw,file=flash-rw.bin -nographic
```

The guest console (SCIF3) is on the terminal. Leave `-nographic` with
`Ctrl-A X`; the QEMU monitor is `Ctrl-A C`.

With the 800x480 display window (macOS):

```sh
build-release/qemu-system-arm -M clarion-qy8,du-dotclk=33333333 \
    -drive if=pflash,format=raw,file=flash-rw.bin \
    -display cocoa,show-cursor=on -serial mon:stdio
```

`show-cursor=on` keeps the host cursor visible: the window hides it when
an absolute pointer device is present.

## 2. Machine properties

Set with `-M clarion-qy8,name=value`; a second `-machine name=value` on
the same command line is merged with the first.

| Property | Default | Purpose |
|---|---|---|
| `dipsw` | `5` | value of the board DIP switches, 0..7 |
| `board` | `auto` | board peripherals by firmware build: `auto`, `g214`, `g218` (see below) |
| `micom` | `on` | built-in companion MCU on SCIF4; `off` lets you attach your own responder via `-serial` |
| `dispmicom` | `on` | built-in display panel MCU on SCIF1; `off` works the same way |
| `gps` | `on` | built-in u-blox GNSS receiver on SCIF2; `off` leaves SCIF2 on `-serial` index 3 |
| `g2d` | `on` | modeled 2DG command-list drawing and synthetic completion; `off` leaves the block unmodelled |
| `g2d-log` | unset | file that receives one JSON line per 2DG start (list address, first 256 words) |
| `audiodev` | unset | `-audiodev` backend for the navigation voice (see below); unset uses QEMU's default backend |
| `audio-rate` | `0` | voice sample rate in Hz; `0` takes it from the guest's SRC3 setup |
| `audio-buffer-ms` | `150` | voice queued before playback starts; raise it if the voice breaks up |
| `can-log` | unset | append CAN frames and mode/filter changes using guest virtual milliseconds |
| `can-replay` | unset | file of periodic `period_ms ID#DATA` receive frames |
| `can-rx` | write-only | inject one `ID#DATA` frame at runtime through QMP |
| `rx-seq` | write-only | schedule `DELAY_MS ID#DATA` frames on the virtual clock |
| `tcu-auto-reply` | `on` | respond to HU CAN records using the virtual-time TCU test policy |
| `tcu-state-reply` | `1` | synthetic value returned for HU `ReadTcuState`; `-1` disables it |
| `tcu-ready` | `off` | report GSM service and subscribed services, and answer the upload-permit settings |
| `tcu-id` | unset | TCU ID in the CAN `ID_INFO` reply, up to 20 characters; the Unit ID screen shows 12 |
| `sim-id` | unset | SIM ID (ICCID) in the `ID_INFO` reply, up to 20 characters |
| `vin` | unset | VIN in the `ID_INFO` reply, up to 17 characters |
| `tcu-sw-version` | unset | TCU software version as `a.b.c`, each 0..255; unset reports `1.0.0` |
| `tcu-hw-version` | unset | TCU hardware version as `a.b.c`; unset reports `0.0.0` |
| `shcore` | `on` | `on` models synthetic CPUCOM startup and initialization-end; `init` keeps only initialization-end; `off` disables SH modeling |
| `gps-lat` | `50.4501` | fix latitude in decimal degrees; writable at runtime with `qom-set` |
| `gps-lon` | `30.5234` | fix longitude in decimal degrees; writable at runtime with `qom-set` |
| `gps-speed` | `0` | speed in knots; a nonzero value advances the position |
| `gps-course` | `0` | course in degrees |
| `du-dotclk` | `33333333` | display dot clock in Hz; `0` disables frame ticks. An assumed reference value, not a measured board clock |
| `du-spi` | `31` | GIC line of the display frame interrupt |
| `i2c` | `on` | I2C0..I2C2 controllers and buses; an address with no device NACKs at once. `off` leaves them unmodeled, so every transfer times out after 3 s |
| `dsp-stub` | `on` | register-file stub for the tuner DSP, I2C0 `0x1c` (requires `i2c=on`) |
| `video-stub` | `on` | register-file stub for the video decoder, I2C0 `0x44` (requires `i2c=on`) |
| `tuner-stub` | `on` | register-file stubs for the tuners, I2C1 `0x60` and `0x61` (requires `i2c=on`) |
| `usb-stub` | `on` | register-file stub for the USB-side chip, I2C2 `0x10` (requires `i2c=on`) |
| `i2c4` | `on` | Bounded I2C4 controller model at `0xffc73000` (the touchscreen bus) |
| `i2c4-recorder` | `off` | transaction recorder on I2C4, address `0x24` |
| `tma460` | `on` | TMA460 touchscreen controller model on I2C4 (requires `i2c4=on`); on the `g214` board a TMA616 at `0x67` instead |
| `tma460-profile` | `on` | Synthetic TMA460 register profile with pointer-to-touch input |
| `tcu` | `on` | Attach the Sierra USB CDC ACM modem model to the EHCI bus |
| `tcu-chardev` | `tcu` | Chardev ID used for modem data when `tcu=on` |
| `tcu-netdev` | unset on direct QEMU runs; `tcu` in `qemu-clarion` | QEMU network backend for the built-in modem and PPP adapter |
| `ignition` | `on` | IGN input; `on` makes the guest see IGN ON, `off` IGN OFF; independent of `tcu` |
| `gpio-port10` | `on` | synthetic GPIO port 10 input while the built-in TCU is enabled |
| `car` | `on` | built-in vehicle sub CPU on HSCIF0 (see "Vehicle sub CPU"); startup only |
| `car-soc` | `65` | state of charge in %, 0..100 |
| `car-range` | `120` | estimated range in km |
| `car-ready` | `on` | car switched on (READY); IGN follows it |
| `car-gear` | `P` | `P`, `R`, `N`, `D` or `B`; `R` also sets `reverse` |
| `car-speed` | `0` | speed in km/h, 0..250; in drive mode the speed the car accelerates to |
| `car-power` | `0` | motor power in kW for static mode, -30..100; negative is regeneration |
| `car-odo` | `45000` | odometer in km |
| `car-plugged` | `off` | charge cable connected; kept, but no frame carries it yet |
| `car-charging` | `off` | charging; keeps IGN on while `car-ready=off` |
| `car-mode` | `static` | `static`, `drive` or `charge` |
| `car-timer1`..`car-timer4` | `unset` | VCM timers (1, 2 charge; 3, 4 climate): `HH:MM-HH:MM [on\|off] [days=DDDDDDD]` (`--:--` for an unset side) or `unset [days=DDDDDDD]`; see "VCM timers" |

### TCU modem model

The Sierra modem uses VID:PID `1199:68ab` and the observed AR8550
seven-interface configuration. CDC ACM interfaces 3 and 4 expose interrupt
IN and bulk IN/OUT endpoints; both route data through the configured QEMU
chardev when one is configured. It is enabled by default, matching the TCU's
presence on the vehicle bus. Without a matching chardev ID or `tcu-netdev`,
the USB device still enumerates, but AT commands receive no response. Use
`tcu=off` to disable the device and the synthetic TCU and GPIO inputs. The built-in AT
modem and PPP adapter are enabled only when `tcu-netdev` names a QEMU network
backend and no chardev is connected. For an isolated QEMU user network:

```sh
build-release/qemu-system-arm \
    -netdev user,id=tcu \
    -M clarion-qy8,tcu=on,tcu-netdev=tcu \
    -object filter-dump,id=tcu-dump,netdev=tcu,file=/tmp/tcu.pcap \
    -trace events=/tmp/tcu-trace.events,file=/tmp/tcu-trace.log
```

The modem answers the observed AT setup and `ATD*99***1#`, then negotiates
PPP LCP/IPCP. IPCP uses the QEMU user-network guest address `10.0.2.15` and DNS
server `10.0.2.3`. PPP IP packets are passed through a QEMU NIC attached to
that backend; the modem model does not implement its own IP stack. The launcher
enables user networking by default; `--no-network` disables that default. A
custom `-netdev` is connected with `-machine tcu-netdev=ID`.
QEMU documents that `restrict=on` still permits explicitly configured
forwarding rules. Do not add `guestfwd` unless the owner authorizes a local
service connection. For example, with a TCP service listening on host loopback
port 1234, an owner-approved opt-in rule would be
`-netdev user,id=tcu,restrict=on,guestfwd=tcp:10.0.2.100:1234-tcp:127.0.0.1:1234`.
Both `restrict=off` and `guestfwd` are disabled by default. See the
[QEMU user networking documentation](https://www.qemu.org/docs/master/system/qemu-manpage.html)
for `restrict` and `guestfwd` behavior.

The model is a regular `usb-cdc-acm` USB device on `usb-bus.0`; `tcu=on` creates
it on the EHCI bus. With `tcu=off`, a
USB device can instead be attached to the same bus through `-device` or QMP.
For a physical TCU, use `-device usb-host,vendorid=0x1199,productid=0x68ab,bus=usb-bus.0`
after the host OS has enumerated the device. A paused-QEMU hotplug check added
and removed `usb-serial` on `usb-bus.0`; this verifies the QEMU bus path, but
does not exercise libusb or a physical TCU. The guest was not rebooted during
that bus check.

When a chardev is configured, the host connects to its socket as a client.
Bytes from CDC bulk OUT are sent to the chardev; bytes received from the
chardev are delivered through bulk IN. When `tcu-netdev` is set without a
chardev, the built-in AT/PPP peer handles modem data and passes negotiated IP
packets to the configured QEMU NIC.
Trace events record control transfers, line coding, DTR/RTS, break, bulk data,
and CDC SERIAL_STATE changes. The event file can enable the `usb_cdc_acm_*`
events listed in `hw/usb/trace-events`. Convert those trace lines to JSONL
when an evidence workflow needs structured records; the device does not write
JSON through `LOG_GUEST_ERROR`.

In the T240 `tcu=on` run, the guest attached its ACM driver, opened the modem
port, completed AT initialization, and entered PPP data mode after
`ATD*99***1#`; this was confirmed by the guest debug log and the nonempty modem
list at `0x94fc4`.

### Board selection

A firmware build is made for one board, so the board is chosen from the
build named in the NK2 image header (12 ASCII characters at NOR
`0xAC0016`), not from the unit model. With `board=auto` the machine prints
one line at start-up:

```
clarion-qy8: unit model QY8252NF, firmware G214ELNI.112, board g214 (auto), TMA616 touch controller
```

| Firmware build | `board` | Touch controller | Units seen |
|---|---|---|---|
| `G214…` | `g214` | TMA616 at `0x67` | QY8202NA, QY8202NC, QY8252NF (2014-2017 Leaf), QY8202PB (e-NV200) |
| `G218…` | `g218` | TMA460 at `0x24` | QY8652NB, QY8602NB, QY8600NE (2018+ Leaf, ZE1) |

With `auto`, an image whose NK2 header names no known build is an error;
name the board explicitly to run it anyway (for example a damaged or erased
NK2 image). The unit model from the `PROD` block is only reported. A
QY7-series unit (SH-4) is rejected: this machine does not model it.

A typical configuration with touch:

```
-M clarion-qy8,du-dotclk=33333333
```

The touchscreen bus, controller, and synthetic profile are enabled by default.
Disable them explicitly with `i2c4=off,tma460=off,tma460-profile=off` when a
test needs the original no-touch behavior.

The register-file stubs ACK every transfer, keep what is written and return
it on reads; an unwritten register reads `0x00`. They stand in for chips the
audio drivers wait on, so the Audio screen, source switching and the
engineering menu work without a tuner model. Turn one off to put a real
model at its address.

### Navigation voice

The guidance voice plays on the host through QEMU's default audio backend,
which on macOS is CoreAudio. `-audio none` silences it. To pick a backend,
name it with `audiodev=ID`:

```sh
-audiodev coreaudio,id=snd0 -machine clarion-qy8,audiodev=snd0
```

An `-audiodev` that the machine property does not name is not used, and
QEMU then has no default backend either: the machine warns and runs
without sound. The same happens with `-nodefaults`.

WinCE sends the voice as 16-bit stereo frames through HPB-DMAC channel 31
to the HPBIF3 data port (`0xFFDA3000`), which feeds SRC3. That port takes
frames at the input sample rate on the virtual clock, so each DMA block
ends when it would on the board, with or without sound on the host. The
frames then wait in a ring that the audio backend empties; playback starts
once `audio-buffer-ms` (150 ms) is queued, which covers the jitter between
the two clocks. The SRC, mixer, volume and SSI stages are not modelled, and
the radio and other sources stay silent.

The rate comes from the guest's SRC3 setup: `IFSVR / 2^22` times the output
rate. The output rate is fixed at 44100 Hz in the model, because the audio
clock is a board oscillator that no register describes; SRC2 is programmed
for exactly 8000/44100, which is where the number comes from. The firmware
writes `IFSVR = 0x200000`, so the voice plays at 22050 Hz. If it sounds too
fast or too slow, set `audio-rate=HZ` to override.

To check a run, write the audio to a file with
`-audiodev wav,id=snd0,path=voice.wav` (quit QEMU cleanly so the header is
finished) and log every DMA block with `-trace clarion_hpbdma_block`. Each
line gives the channel, plane, source address, word count and an FNV-1a
hash of the data, so a repeated block shows as a repeated hash.

### GNSS receiver

The built-in `clarion-ublox` device is connected to SCIF2 and enabled by
default. It answers UBX configuration requests with ACK-ACK, answers MON-VER,
and publishes the configured NAV messages and NMEA RMC, VTG, GGA, GSA, GSV,
and GLL sentences once per guest-clock second. GLL is deliberately last: the
unit's locator hands a buffered NMEA group to its parser when it receives a
sentence whose identifier ends in `GLL`.

Use `gps=off` to leave SCIF2 available through `-serial 3`. The position
properties accept decimal strings; for example, a QMP `qom-set` of `gps-lat`
or `gps-lon` changes the next receiver update. The clock comes from QEMU's
guest RTC, so `-rtc base=...` makes runs reproducible.

### 2DG blitter

The `clarion-2dg` model is mapped at `0xffe80000`. It reads command lists,
executes the currently modeled drawing operations, provides register
readback, and raises a synthetic blit-completion interrupt. Completion follows
a synthetic 1 ms virtual-clock delay; the `+0x0c` bit 0 interrupt-enable
interpretation is also synthetic. The model is enabled by default and can be
disabled with
`-M clarion-qy8,g2d=off` (or `QY8_G2D=off` with `tools/qy8_run.sh`).

For drawing commands, the persistent window clip registers
(`CLIP_MIN`/`CLIP_MAX`) are applied only when the command header carries
`M2DG_F_WCLIP` (`0x1000`). The system clip remains active for every command;
one-shot `CLIPRECT` and `CLIPPATH` handling is independent of the window-clip
flag. This behavior is inferred from QY7 command-list diagnostics and is an
emulator model, not a hardware specification.

Set `g2d-log=/path/to/file.jsonl` to append one JSON record per start,
including the virtual-clock timestamp, list address, and first 256 words.
This log is disabled by default.

### SH core host interface

The `clarion-shcore` model is enabled by default and mapped at `0xfe700000`
with a `0x3c`-byte register window. GIC SPI 54 is demultiplexed through INTC2 status word
`0xfe78208c`, bit `0x10000`. A guest write with bit 0 set to HPB `+0x04`
arms or rearms a synthetic 100 ms virtual-clock delay. When it expires, the
model sets `+0x1c` bit 2 and raises the level-triggered interrupt. A guest
write with bit `0x100` set to `+0x1c` acknowledges the event and lowers the
line. Reads of `+0x08` always return zero and reads of `+0x30` always return
bit 0 clear. `shcore=init` preserves this initialization-end-only behavior.

With `shcore=on`, a 0x2000-byte shared CPUCOM window is also mapped at
`0xfe790000`. The model completes guest Tx doorbells and returns synthetic
responses for the registered local Bluetooth task: configuration, start,
stop, security, local-name, and SSP IO-capability confirmations, followed by
an application-init indication. Reply status, Bluetooth address, version,
and service fields are synthetic values inferred from the guest receiver.
No packets were captured from a real SH core or Bluetooth module. Other tasks
and functions are logged without a response; profile traffic is not modeled.
Disable the model with `-M clarion-qy8,shcore=off` (or `QY8_SHCORE=off` with
`tools/qy8_run.sh`).

### CAN controller

The Renesas controller is mapped at `0xfffd1000`. `can-log` appends one
line per observed TX/RX frame and mode or filter change. Frame lines use
`guest_ms=... direction=... mailbox=... id=... format=... dlc=... data=...`;
the timestamp uses the QEMU virtual guest clock. Receive injection matches
the ID against an armed mailbox; receive masks are not modeled. For example,
inject a standard frame after the guest has configured mailbox 0 for ID
`0x683`:

```json
{"execute":"qom-set","arguments":{"path":"/machine","property":"can-rx","value":"683#400d81"}}
```

At launch, set `can-log` and `can-replay` as machine properties:

```sh
-M clarion-qy8,can-log=/tmp/qy8-can.log,can-replay=/tmp/can-replay.txt
```

Replay files contain one periodic frame per line. Blank lines and lines
beginning with `#` are ignored:

```text
# period in ms, then can-utils style ID#DATA
100 683#400d81
```

`can-rx` is write-only; set it with QMP after machine initialization. A frame
with no configured receive mailbox is still recorded in `can-log` with
`mailbox=-1`. Standard-ID frames (`<= 0x7ff`) from `can-rx`, `can-replay`,
or `rx-seq` that match no receive mailbox are forwarded to the vehicle sub CPU
when `car=on` and HSCIF0 has no chardev; frames are dropped while the sub-CPU
link is not yet established or its transmit queue holds 32 or more frames
(the car model itself stops queuing at 8). Above the link limit (~150 frames/s
together with model frames), frames are dropped. TCU auto-reply frames
(`source=tcu-auto-reply`) are never forwarded to the sub CPU.

`rx-seq` schedules a one-shot sequence through the same receive path. Its
semicolon-separated items are `DELAY_MS ID#DATA`; each delay is relative to
the preceding frame, and the first delay starts when `rx-seq` is set. For
example:

```json
{"execute":"qom-set","arguments":{"path":"/machine","property":"rx-seq","value":"12 6ac#21414141414141;12 6ac#22414141414141"}}
```

Only one sequence can be active at a time. A new sequence requested while one
is pending returns an error. Every frame is delivered by a `QEMU_CLOCK_VIRTUAL`
timer and recorded in `can-log`.

`tcu-auto-reply=on` enables the policy responder for standard HU frames
on CAN ID `0x62c`. Each response is delivered to ID `0x6ac` two virtual
milliseconds after its trigger and is tagged `source=tcu-auto-reply` in
`can-log`. A single-frame HU message receives `e0 <marker>`; a first frame
receives ISO-TP CTS flow control (`30 00 00 ff ff ff ff ff`), and completion
of its consecutive-frame message receives `e0 <first-frame marker>`. The HU
heartbeat `f0 23 0a 01 …` receives `f0 23 0a 02 00 00 00 00`. The default is
on with `tcu=on`; `tcu=off` disables the responder. `tcu-state-reply` controls
the synthetic response to `ReadTcuState`.

The responder also sends the TCU's `ID_INFO` record (command `0x233`, bytes
`46 6c`). `ComMid.exe` reads it at fixed offsets after the ISO-TP marker byte:

| Offset | Length | Field |
|---|---|---|
| 0 | 2 | command and operation, `46 6c` |
| 2 | 1 | status; anything but `00` makes the head unit drop the record |
| 3 | 20 | TCU ID, ASCII; leading NUL bytes are skipped |
| 23 | 20 | SIM ID (ICCID), ASCII, NUL-padded |
| 43 | 17 | VIN, ASCII |

That is 60 bytes, but `CAN.dll` gives the TCU channel (`0x62c`/`0x6ac`) a
36-byte ISO-TP receive buffer. A first frame that announces more is answered
with flow status 2 (`32 ff ...`, overflow) and the message is dropped. Longer
records are split into segments instead. Every message starts with a marker
byte:

| Bits | Meaning |
|---|---|
| 7 | stream |
| 6..4 | record number |
| 3 | another segment follows |
| 2..0 | segment index, from 0 |

The head unit acknowledges each segment with `e0 <marker>` and joins the
segments before `ComMid.exe` sees the record.

With `tcu-id`, `sim-id` and `vin` all unset the reply is one 36-byte message
whose 32 field bytes are `A`: the head unit shows SIM ID `AAAAAAAAAAAA` and
masks the TCU ID, because the Unit ID Information screen puts a dash after
the fourth character and has room for 12. A `tcu-id` and a `sim-id` of up to
12 characters still fit one message. A longer `sim-id` or a `vin` sends the
full record in two segments, 36 bytes with marker `x8` and 26 bytes with
marker `x1`:

```sh
-M clarion-qy8,tcu-id=000000000000,sim-id=89000000000000000000,vin=SJNFAAZE0U0000000
```

The values are printable ASCII without spaces. They can be changed at runtime
with `qom-set`, but the head unit asks for `ID_INFO` once during TCU start-up.

The responder follows the head unit's flow control for these messages: status
1 (wait) holds the consecutive frames, any other non-zero status drops them
and logs `event=tcu-auto-flow-abort`, and a non-zero block size limits the
frames sent before the next flow-control frame.

Records are named by an 11-bit function ID and a 4-bit operation packed into
the two bytes after the marker (`ID << 5 | operation`): operation `0` sets,
`1` reads, `c` answers either and `d` is a notice. `ID_INFO` is `0x233`
operation `c`.

`tcu-ready=on` makes the responder act like a registered TCU with coverage.
After the head unit acknowledges the ID record, and again after each
`ReadTcuState`, it sends two notices:

| Bytes after the marker | Function | Meaning |
|---|---|---|
| `20 6d <state> 02 01 14` + 7 zero bytes | `0x103` status | TCU state, action list, GSM in service, RSSI 20 of 31 |
| `20 8d e0 08 08 00` | `0x104` provision | all three service bits set |

The status payload is 11 bytes, the length a TCU sends, so it travels as a
first frame and one consecutive frame. `ReadTcuState` gets the same 11 bytes
as `20 6c`. `<state>` is `tcu-state-reply`.

It also answers the requests below. Without it they get only the `e0`
acknowledgement: the permit settings fail on the head unit with "unknown
error" and the version read times out after 1.5 s. Both permits start as on
and follow what the head unit sets:

| Head unit sends | Function | Reply |
|---|---|---|
| `02 01` | `0x010` hardware version, read | `02 0c <a> <b> <c>` |
| `02 21` | `0x011` software version, read | `02 2c <a> <b> <c>` |
| `46 61` + nav ID and map version | `0x233` `ID_INFO`, read | the `46 6c` record again |
| `48 00 <v>` / `48 01` | `0x240` driver info upload permit, set / read | `48 0c 00 <v>` |
| `48 80 <v>` / `48 81` | `0x244` probe upload permit, set / read | `48 8c 00 <v>` |
| `48 a0` | `0x245` probe info delete | `48 ac 00` |

These records leave one at a time, each after the head unit has acknowledged
the one before. `tcu-sw-version` and `tcu-hw-version` fill the version
replies; the head unit logs the three bytes as upper, middle and lower.

QY7 does not use this responder. Its IDs come from the USB modem's
`AT+XNAD_DCM_PARAMS_*` replies, which are fixed placeholders.

### Vehicle sub CPU

The Leaf's vehicle CAN (charge, range, gear, speed, power, odometer) does
not pass through the SoC's CAN controller. `CAN.dll` takes it from a sub CPU
on HSCIF0, which the guest opens as `SCI6:`. The link uses the QY7 sub-CPU
framing (`hw/misc/clarion_scpu.c`): `10 02 | body | 10 03 | BCC`, each frame
answered with `10 06`.

`car=on`, the default, puts that sub CPU and a small car model
(`hw/misc/clarion_qy8_car.c`) on HSCIF0. The model answers the hello (`23`)
with a version block, acknowledges the registrations (`41`..) and transmit
requests (`51`..), and then sends every registered ID it knows at its period
on the virtual clock: 100 ms, or 500 ms for `0x5b3`, `0x5a9`, `0x5e3` and
`0x5f9`. A frame waits for the guest's `10 06` to the one before, 200 ms at
most.

The `car-*` properties can be changed with `qom-set` while the guest runs;
the next frame carries the new value. Both firmware families are served
without a switch, because a unit only gets the IDs it registered: G214 reads
the range from `0x2de` (0.1 km), G218 from `0x5a9` (km).

| ID | Carries |
|---|---|
| `0x50d` | state of charge |
| `0x5bc`, `0x5b3` | battery GIDs, derived from the charge (281 at 100 %) |
| `0x5a9`, `0x2de` | estimated range |
| `0x260` | motor power: raw 2000 is 0 kW, 20 steps per kW up to 100 kW, 2000 steps for 30 kW of regeneration |
| `0x510` | energy counters, Climate Control (0 kW) and Other (0.3 kW) gauges |
| `0x280`, `0x355` | speed, km as the distance unit |
| `0x5c5` | odometer |
| `0x421`, `0x60d`, `0x50a` | gear, READY, ignition |
| `0x5f9` | the VCM timers and clock, see "VCM timers" |
| `0x54a`, `0x54b`, `0x5e3`, `0x625`, `0x481` | zeros |
| `0x286` (VDC), `0x5ea` (ADAS), `0x5c2`, `0x5ed`, `0x5f1` (AVM), `0x57a` (sonar) | zeros, so the CAN receive monitor sees every group |
| `0x002` (STRG) | steering angle 0, sensor valid and calibrated (`b3` = `07`), counter and checksum in `b4` |
| `0x180`, `0x1f9`, `0x551`, `0x580` (ECM), `0x284`, `0x285`, `0x354` (VDC), `0x5b0` (IDM) | zeros, the G214 groups |

A registration with `'1'` in its third byte asks the sub CPU to watch the
ID. `CAN.dll` starts such an ID as lost (`'4'`) and only a status message
`64 <id> '3'` marks it as received; frames alone do not. The model sends
that message once, ahead of the first frame after each registration, for both
its own IDs and externally injected IDs not in the model table.

While frames for a model ID arrive externally (via `can-rx`, `can-replay`, or
`rx-seq`), the model suppresses its own copy of that ID. It resumes sending
its own data after three of that ID's own periods pass without an external
frame.

#### VCM timers

The charge and climate timer screens talk to the VCM with three IDs. The
layouts are those of Vehicle.exe on the G214 (ELNI) builds; the G218 (ZE1)
builds use the same ones.

- `0x5fb` (head unit, cyclic, 6 bytes): the request. `b0` start hour `<<3`
  | start minute / 10, `b1` timer `<<5` | end hour, `b2` end minute / 10
  `<<5` | request code `<<2` | on `<<1` | flag, `b3`..`b4` seven 2-bit day
  fields. `ff 1f e0 00 00 00` is idle. Hour 31 and minute 7 mean "unset".
- `0x5fc` (head unit, cyclic, 7 bytes): the head unit's clock, `b0` hour
  `<<3` | weekday (Sunday 1), `b1` second `<<2`, minute in `b1` bits 1..0
  and `b2` bits 7..4. Hour 31, minute 63 or weekday 0 are invalid. Before
  the first valid `0x5fc`, the VCM clock comes from `qemu_get_timedate()`;
  afterwards it follows `0x5fc` and advances on `QEMU_CLOCK_VIRTUAL`.
- `0x5f9` (VCM, 8 bytes): one timer per frame. `b0` start hour `<<3` |
  start minute / 10, `b1` timer `<<5` | end hour, `b2` end minute / 10
  `<<5` | status `<<2` | day 0, `b3` flag `<<7` | day 1 `<<5`, `b4` day 3
  `<<6` | clock minute, `b5` clock hour `<<3` | weekday (0 none, Sunday 1),
  `b6` day 4 `<<2`, `b7` day 5 `<<6` | day 6 `<<4` | on `<<3` | day 2.

The head unit starts the cyclic frames with sub-CPU message `54` and
changes their data with `55`; the model reads both, and `51`. With no
request the model sends the four timers in turn. A request (`0x5fb` naming
timer 1..4) is answered at once and from then on with that timer, with the
status Vehicle.exe waits for: 0 for a read (code 0), 2 for the two write
steps (codes 1, 2), 4 for the commit (code 4), which stores the written
timer; code 3 drops it. Every new `0x5fb` and `0x5fc` is logged with
`-d guest_errors`. `car-timerN` reads back and sets the stored timer:
`HH:MM-HH:MM [on|off] [days=DDDDDDD]` (using `--:--` for an unset start or
end, e.g. `00:10---:--` or `--:---06:50`) or `unset [days=DDDDDDD]` when
neither side is set. Minutes must be multiples of 10 and each `D` is
`0`..`3`; a trailing ` (being edited)` suffix is accepted for round-trip.
Writing cancels any pending edit for that timer.

`car-mode`:

- `static`: the values stay as set.
- `drive`: with `car-ready=on` and gear `D`, `B` or `R` the car pulls away
  from standstill to `car-speed` (1.5 m/s² up, 1 m/s² down). The odometer
  rises, charge and range fall in the ratio they had when last set, and the
  motor power follows the road load. Selecting it sets `car-ready=on`.
- `charge`: the charge rises by 0.02 % per second and the range with it.
  Selecting it sets `car-plugged` and `car-charging`.

Three board inputs follow the car while `car=on`: `ignition` is
`car-ready` or `car-charging`, `reverse` is gear `R`, and `speed-kmh` is the
car's speed in drive mode and 0 otherwise. They are written when the car's
value changes, so a direct `qom-set` of one of them holds until then. Not
wired: `yaw-rate`, the GPS position and speed, the parking brake and the
lights. A car that drives therefore counts distance but does not move on
the map; the route player still does that.

A chardev on HSCIF0 (the seventh `-serial`) takes the place of the built-in
model, so an external responder keeps working; `car=on` is then ignored
with a warning.

```sh
qemu-clarion --read-only NOR CARD -M clarion-qy8,car=on,car-soc=65,car-range=120
# then, over QMP
{"execute": "qom-set", "arguments": {"path": "/machine", "property": "car-range", "value": 40}}
```

## 3. Serial ports and SD cards

**`-serial` order.** The first one is SCIF3 (the console), then SCIF0,
SCIF1, SCIF2, SCIF4, SCIF5, HSCIF0. With `micom=on` and `dispmicom=on`,
SCIF4 and SCIF1 are taken by the built-in models. HSCIF0 is the vehicle
sub-CPU link; with `car=on` and no seventh `-serial` the built-in car model
answers there.

**SD cards.** Both slots always exist; without an image a slot is empty.

```sh
-drive if=sd,index=0,format=raw,file=sd.img    # front slot; index=1 is the second one
```

**SDHI clock gating (SCLKEN).** On real hardware, SDHI commands and bus operations require an active SD clock (`SD_CLK_CTRL.SCLKEN = 1`, bit 8). The bootloader enables `SCLKEN` only for the duration of each command/transfer and clears it (`0x0001`) immediately afterwards. In the unclocked mode (`input-clock-hz` unset, used by `clarion-qy8`), any SD command issued while `SCLKEN = 0` is deferred until the guest writes `SD_CLK_CTRL` with `SCLKEN = 1`. A deferred command start triggers the trace event `renesas_sdhi_deferred_start`.

## 4. Pointer input

With `tma460-profile=on`, pointer events are reported only after the
controller exits bootloader and enters working mode. Button transitions are
preserved until the previous report is read; intermediate movement can be
coalesced. Raw report coordinates use the target profile offsets `X + 14`
and `Y + 9`. Y is reported bottom to top (`479 - Y`), because `kepdrv.dll`
mirrors it before it posts the touch to the window.

| Pointer event | TMA460 event ID | Queue state |
|---|---:|---|
| Left button down | 1 | Pressed |
| Movement while held | 2 | Pressed |
| Left button up | 3 | Released |

The same input path can be scripted over QMP (`-qmp
unix:path,server=on,wait=off`), with coordinates on the `0..0x7fff` scale.
The handler is bound to the display, so the events need `"device": "qy8-du"`;
without it QEMU answers "Input handler not found":

```json
{"execute": "qmp_capabilities"}
{"execute": "input-send-event", "arguments": {"device": "qy8-du", "events": [
  {"type": "abs", "data": {"axis": "x", "value": 16383}},
  {"type": "abs", "data": {"axis": "y", "value": 16383}},
  {"type": "btn", "data": {"button": "left", "down": true}}]}}
```

followed by the same event with `"down": false`.

### Panel keys and knobs

The display panel MCU (`dispmicom`) sends the bezel keys as command `0x34`
(matrix code, bit 7 = pressed) and the two knobs as command `0x35`
(sign-magnitude detents). Host keys map to the same functions on QY8 and QY7;
the codes come from the `kepdrv.dll` `InputLcdKey` tables, and `panel=row|jpn`
picks the column (`row` for EUR and USA units, the default).

| Host key | Function | QY8 `row` | QY8 `jpn` |
|---|---|---:|---:|
| `M` (or `F4`) | MAP | `0x00` | `0x32` |
| `N` (or `F1`) | MENU | `0x13` | `0x01` |
| `Esc` (or `F2`) | BACK | `0x30` | `0x03` |
| `D` (or `F3`) | ☀/☾: day/night; hold: display off | `0x20` | `0x31` |
| `C` (or `F5`) | CAMERA | `0x01` | `0x13` |
| `A` (or `F6`) | AUDIO | `0x03` | `0x30` |
| `[` / `]` (or `F7` / `F8`) | SEEK back / forward | `0x31` / `0x32` | `0x00` / `0x20` |
| `Enter` (or `F9`) | TUNE press | `0x21` | `0x10` |
| Up / Down, PageUp / PageDown, mouse wheel | TUNE knob | `0x35` | `0x35` |
| `=` / `-` | VOL knob | `0x35` | `0x35` |
| `O` | POWER (VOL knob push) | bare `0x37` frame | bare `0x37` frame |
| `B` | brightness (QY7 only) | — | — |
| `T` | STATUS | MCAN `0x31` | MCAN `0x31` |
| `Z` | ZERO EMISSION | MCAN `0x4c` | MCAN `0x4c` |

STATUS and ZERO EMISSION have no panel code: they come from the MCAN switch
panel (`hw/misc/clarion_mcan_panel.c`, shared with QY7) through the CAN model.
The head unit polls the panel with `f0 23 0a 01 ff ff ff ff` every 500 ms,
on `0x601` on G214 boards and `0x603` on G218; once the first key started
it, the panel answers each poll with `f0 23 0a 02 00 00 00 00` on `0x681` /
`0x683`. A key sends the QY7 sequence on that ID: `E0` and the type-2 setup
on the first key, then the press/release pair `04 <seq> 40 0d <code|80>`,
`04 <seq> 40 0d <code>`. Other frames the head unit sends to the panel are
logged with `-d guest_errors`.

Keys can also be injected over QMP: `qom-set` on `/machine/panel-micom` with
`key="CODE[,HOLD_MS]"` (hex matrix code, default hold 150 ms) or a raw frame
body with `frame="35 01 00"`. A zoom knob and the remaining bezel keys have
no established codes yet.

The board micom answers the GPIO reads and writes EdaDrv sends it. Pin 22
(`EVT_GPIO_DSP_INIT`) reads 1, so the tuner code loads its DSP and band
changes are immediate; `-global clarion-micom.dsp-init=off` makes it read 0.
`qom-set` on `/machine/board-micom` with `inject="80 aa 0d 00 00 00 32 16"`
queues a frame with that DATA to the head unit.

## 5. Diagnostics

**Environment variables** (the main ones):

| Variable | Effect |
|---|---|
| `QY8_SCIF3_TXI=0` | disable the SCIF3 transmit interrupt |
| `QY8_CAN=off` | remove the CAN controller model |
| `QY8_SGX=off` | remove the GPU model |
| `QY8_SGX_EXEC=1`, `QY8_SGX_NULLRENDER=all` | the mode MIRROR needs, see the MIRROR section |
| `QY8_UNIMP_PC=1` | add the guest code address to the unimplemented-peripheral log |

**The usual QEMU tools:**

* `-d unimp -D file` logs accesses to unimplemented devices and the model
  traces;
* `-s -S` waits for gdb/lldb on port 1234. Use hardware breakpoints for
  code that executes from flash;
* `-monitor tcp:127.0.0.1:PORT,server,nowait` gives a monitor, including
  `screendump file.ppm`.

## 6. MIRROR: GPU-rendered content in the window

The GPU model (`hw/display/clarion_sgx.c`) accepts commands but does not
rasterize. MIRROR works around that: a TCG plugin intercepts the guest's
EGL/GLES calls, replays them on the host GPU through ANGLE and puts the
finished frame into the guest display buffer.

MIRROR has three parts, and at the moment they are built separately from
QEMU. Only the first one can be built from this branch alone. The plugin
is tied to the current GPU approach and is expected to change; a shader
translator is planned for this branch so that pre-translated shaders are
no longer needed:

* **ANGLE** - the host EGL/GLES implementation;
* **the renderer** (`libqy8r`) - a thin layer over ANGLE.
  `subprojects/qy8r/` holds a basic version; the plugin needs an extended
  one (texture upload and copy) that is not in this branch yet;
* **the plugin** (`qy8_m138_plugin`) - not in this branch yet. It also
  needs translated guest shaders and their lookup table, which are
  specific to the guest image.

Build steps on macOS:

1. **ANGLE** (Metal backend) from the official sources; `args.gn`:

   ```
   is_debug = false
   is_component_build = false
   symbol_level = 0
   angle_enable_metal = true
   angle_enable_vulkan = false
   angle_enable_gl = false
   angle_enable_swiftshader = false
   angle_build_tests = false
   use_custom_libcxx = false
   treat_warnings_as_errors = false
   ```

   You need `libEGL.dylib` and `libGLESv2.dylib`.

2. **The renderer:**

   ```sh
   clang -dynamiclib -fPIC -O2 -D__APPLE__ -I<dir with qy8r.h> \
       -I<angle>/include qy8r.c -L<angle>/out/Release -lEGL -lGLESv2 \
       -Wl,-rpath,<angle>/out/Release -o libqy8r.dylib
   ```

3. **The plugin** (QEMU must be configured with `--enable-plugins`; the
   plugin headers come from this branch):

   ```sh
   clang -dynamiclib -fPIC -O2 -D__APPLE__ -undefined dynamic_lookup \
       -I include/plugins -I<dir with the shader tables> \
       $(pkg-config --cflags glib-2.0) qy8_m138_plugin.c \
       -o qy8_m138_plugin.dylib $(pkg-config --libs glib-2.0) -ldl
   ```

Running:

```sh
QY8_SGX_EXEC=1 QY8_SGX_NULLRENDER=all \
build-release/qemu-system-arm \
    -M clarion-qy8,du-dotclk=33333333 \
    -drive if=pflash,format=raw,file=flash-rw.bin \
    -display cocoa,show-cursor=on -serial mon:stdio \
    -plugin file=qy8_m138_plugin.dylib,out=mirror.calls.jsonl,qy8r=libqy8r.dylib,artifacts=<shaders>,lookup=<table.tsv>,lookup_sha256=<sha256 of the table>,mirror=1,present=1
```

`QY8_SGX_NULLRENDER=all` is a diagnostic mode: the model reports each
render as complete without drawing anything; the pixels come from the
plugin only. Current limitation: only the first few frames are presented;
the guest is not redrawn after that.

## 7. Limitations

* The GPU model does not rasterize; GPU-rendered content appears in the
  window only through MIRROR (see the MIRROR section).
* Not modeled: the CAN bus beyond the controller itself, USB devices other
  than the optional experimental TCU CDC ACM model, and I2C devices other
  than the TMA460.

## Guest debug output

The `--dbgprint FILE` launcher option enables the bundled
`clarion-dbgprint` plugin. It prints calls to `NKDbgPrintfW`,
`NKvDbgPrintfW`, and `OutputDebugStringW` as `DBG <return-address> <text>`.
ARM arguments are read from R0-R3 and then the stack. Wide `%s`, narrow
`%S`, integer, pointer, and character conversions are supported. The plugin
scans the NOR image for kernel XIP exports when it starts.

```sh
build-release/qemu-clarion --read-only --dbgprint guest-debug.log NOR
```

The launcher finds the plugin in the release package or build tree. XIP
export addresses are fixed virtual addresses and do not require runtime
relocation. For manual use, `-plugin PATH,image=NOR,out=FILE` performs the
same scan; `syms=FILE` remains available as a fallback for explicit address
lists.

## Diagnostics

Normal runs keep model diagnostics out of stderr. QEMU startup errors, real
model errors, the launcher messages, and the unit/board identification remain
visible.

| Diagnostic | Enable it with |
|---|---|
| SGX kick decode and page-table detail | `QY8_SGX_KICKS=N` (number of initial kicks to report; default `0`) |
| SGX address/range, graph, shader, and renderer probes | Existing `QY8_SGX_*` options; for SGX address dumps also set `QY8_SGX_KICKS` above zero |
| Renderer GL call log and frame dumps | `QY8_RENDER_LOG=PATH` and `QY8_RENDER_DUMP_DIR=DIR` |
| Guest accesses and model events logged with `LOG_GUEST_ERROR` | `-d guest_errors` |
| Display-micom protocol stream | `-trace 'clarion_dispmicom_*'` |
| Bytes to and from the audio I2C stubs | `-trace 'clarion_i2c_stub_*'` |
| One line per finished HPB-DMAC block, with a data hash | `-trace clarion_hpbdma_block` |
| Voice sample rate chosen by the HPBIF3 model | `-trace clarion_hpbif_rate` |

Examples:

```sh
# Display-micom protocol
build-release/qemu-clarion --read-only --headless NOR \
    -trace 'clarion_dispmicom_*'

# SGX report for the first two kicks
QY8_SGX_KICKS=2 build-release/qemu-clarion --read-only --headless NOR

# Other guest error events (can be verbose)
build-release/qemu-clarion --read-only --headless NOR -d guest_errors
```

## QY8 reset and watchdog

The QY8 reset block at `0xffcc0000` models the watchdog registers used by
`nk.exe`: WTCNT at `+0x00`, WTCSR at `+0x04`, RSTWDT at `+0x08`, and RSTCR
at `+0x0c`. Keyed writes use `0x5a` for WTCNT, `0xa5` for WTCSR, `0x55` for
RSTWDT, and `0xa55a` in the upper half of RSTCR. The kernel's normal path
clears the WTCSR overflow flag and writes `0xa55a0001` to RSTCR; live
QY8652NB traces show that it then feeds the watchdog with zero WTCNT writes.
The updater instead programs a nonzero timeout, enables WTCSR, and waits for
the watchdog reset.

The firmware does not identify the meaning of RSTCR bit 0. The model treats
it as inhibiting the normal watchdog reset, and treats a subsequent nonzero
WTCNT configuration as an explicit request to arm the reset path for the
updater. This interpretation is inferred from the normal and updater code
paths. Other reset-block offsets observed during startup (`+0x80` and
`+0x88`) remain unmodeled.

## Motion sensors

QY7 and QY8 share the `clarion-motion-sensors` sysbus device in
`hw/misc/`. It models the SPDPLS-B pulse counter and gyro-A registers,
with live `speed-kmh`, `yaw-rate`, `level-irq`, `a7-alias`, and
`pulses-per-km` properties. QY7 enables pulse IRQ mode and the A7 aliases;
QY8 uses a level IRQ on GIC input 109 (interrupt ID 141), with the A and B
windows at `0xffc5a000` and `0xffc5b000` and no A7 aliases.

The QY8 machine exposes `speed-kmh` and `yaw-rate` for synthetic vehicle
motion, plus read-only `odometer-m`. `gps-speed-kmh` and numeric
`gps-course` independently control the built-in u-blox GPS model;
`gps-speed` remains available in knots. The route player updates the GPS
properties as well as the motion inputs, so a straight segment followed by
a left turn can be replayed while tracing `gic_*` events and filtering
interrupt 141. `-d unimp` helps identify accesses that remain unknown in the
gyro-A window.

The QY8's GIC SPI 109 is level-sensitive. A short pulse can disappear before
the CPU acknowledges it, so the shared device holds the IRQ high at each
100 ms latch until the guest reads SPDPLS-B `+0x10`; that read lowers the
line and allows the guest to re-enable the interrupt. QY7 retains its pulse
and INT2 path. For the gyro, QY7 uses A `+0x30` with zero `0x5000`. QY8 G214
and G218 read channel 0 at A `+0x30` with the same zero. Their GPS antenna
check (model driver type 2 in the PROD block, not 0x23) reads channel 4 at
`+0x40` with antenna power off, then on (BCTL `+0x04` bit 2), and needs
`(off - on) / 10` in `0x54..0x3ba`. Both return `0x9000` off and `0x8000` on.
The device's `gyro-offset`, `gyro-zero`, `adc4-ant-off` and `adc4-ant-on`
properties select these layouts, and `board=` picks them for QY8; the
QY7 scale and yaw-rate sign are shared. Trace actual register reads with:

```sh
build-release/qemu-clarion --read-only --headless NOR \
    -trace 'clarion_motion_sensors_gyro_read'
```
