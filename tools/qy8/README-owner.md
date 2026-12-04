# QY8 emulator tools

Launchers and simulators for the QY8 head unit emulator. Everything runs from this folder. The
helper scripts in `sim/` are found next to the launcher first, then at the old work-tree paths.

## Setup

- Build the emulator, or point `QY8_BUILD` at a finished build dir.
- Copy `units.example` to `~/.config/qy8boot/units` and fill in your card and NAND paths.
- Copy `emulated-ids.example` to `~/.config/qy8boot/emulated-ids`. It holds fake IDs only (all
  contain `99999`). qy8boot gives each unit one of them unless you pass `--real-ids`.

## Tools

- `qy8boot` is the front end: `qy8boot UNIT [VARIANT] [flags]` or `qy8boot CARD [flags]`.
  `qy8boot --list` shows units and cards, `--dry` prints the commands.
- `qy8boot.sh` is the engine behind it. It copies the NAND, applies the unit ID, starts QEMU and
  waits for the HMI.
- The machine has a built-in vehicle sub CPU (`-M car=on`): SOC, range, gear, speed, power gauge.
  Without a car the Energy Information screen shows `****`. `sim/carsim.py` is the same job as an
  external process on serial SCI6.
- `sim/mcankey.py` is the AZE0 bezel panel on M-CAN. `serve` answers the head unit, a key name
  (`menu`, `map`, `radio`, ...) presses that key.
- `sim/prodid.py` writes an emulated Unit ID into a NAND copy.
- `sim/confset.py` sets configuration flags in a NAND copy. It refuses to write under protected
  dump folders.
- `qy8key.py`, `tap.py`, `qmp.py` send keys, touches and QMP commands to a running emulator.
- `qy8drive` drives a route. `package-app.sh` builds the macOS app.

## Main commands

    qy8boot qy8202na iceland -H                 boot a ZE0 with its default card, window on screen
    qy8boot qy8202na iceland --car --keys -H    add the built-in car and the bezel keys
    qy8boot qy8202na iceland --car="--soc 30 --range 50 --gear D --ready" -H
    qy8boot qy8202na iceland --carsim -H        the external carsim.py instead

`--car` adds `car=on` to the machine options. The start values are `car-soc` 65, `car-range` 120,
`car-gear` P and `car-ready` on. `--car="ARGS"` (or `QY8_CARSIM_ARGS`) maps the carsim-style flags
`--soc`, `--range`, `--gear`, `--ready`, `--mode`, `--power` and `--speed` onto the `car-*`
properties and refuses any other flag. Change them while running with `qom-set` on the machine.
If `QY8_SCI6` is set, `--car` leaves the machine alone.

`--carsim[=ARGS]` sets `QY8_SCI6` to `/tmp/carsim-<unit>.sock`, starts carsim and stops it with
QEMU. Its default args are `--soc 65 --range 120 --ready --gear P`; `QY8_CARSIM_ARGS` changes the
default and `--carsim="ARGS"` replaces it for one run. Log: `<workdir>/carsim.log`.

With `--keys`, send a key from another shell:

    python3 sim/mcankey.py /tmp/qy8202na.qmp menu

Then tap Info, Vehicle, Energy Information with `tap.py`. Estimated Range should read 120 km.
