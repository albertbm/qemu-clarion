==================
Leaf HU Emulator
==================

This is a fork of `QEMU <https://www.qemu.org/>`_ that emulates the boards
of Clarion head units fitted to the Nissan Leaf, well enough to boot their
original Windows CE firmware. It exists to study and repair these units
without risking the one in the car.

No firmware is included. You supply dumps taken from your own unit, usually
with `LeafSDTools <https://github.com/developerfromjokela/leafsdtools>`_,
which runs from an SD card in the unit's update mode and writes the NOR
flash to the card.

Supported head unit models and their firmware builds are listed in
`docs/clarion/units.md <docs/clarion/units.md>`_. The launcher picks the
machine from the ``QY7`` or ``QY8`` prefix of the unit model, so other
units of these series run too.

Developed and tested on macOS (Apple Silicon); release packages are also
built for Linux (x86_64). Windows is not built.

Building
========

Dependencies on macOS: Xcode Command Line Tools, Python 3, and
``brew install ninja pkg-config glib pixman``.

.. code-block:: shell

  mkdir -p build-release && cd build-release
  ../configure --target-list=arm-softmmu,sh4-softmmu \
      --disable-werror --enable-plugins --disable-docs
  ninja qemu-system-arm qemu-system-sh4 qemu-clarion contrib-plugins
  cd ..

Use this optimized build to run units. A debug build
(``../configure … --enable-debug`` in a separate ``build`` directory) is
only for QEMU assertions and symbols: the guest is noticeably slower in it
and the QY8 user interface misses its first screen.

On macOS, ``scripts/build-macos-app.sh build-release/qemu-clarion`` wraps
the build in ``Leaf HU Emulator.app``, so the menu bar and Dock show that
name and the app icon (``scripts/macos-app/AppIcon.icns``).

Releases / binary packages
==========================

Every tagged release (``v*``) on the GitHub Releases page carries ready-made
archives, ``qemu-clarion-<tag>-<os>-<arch>.tar.gz``, for macOS (arm64) and
Linux (x86_64). Each one holds the launcher, both emulation engines
(``libexec/``) and all the shared libraries they need (``lib/``), so nothing
else has to be installed.

.. code-block:: shell

  tar xzf qemu-clarion-<tag>-darwin-arm64.tar.gz
  cd qemu-clarion-<tag>-darwin-arm64
  xattr -dr com.apple.quarantine .      # macOS only: the binaries are not notarized
  ./qemu-clarion NOR [SD]

For Linux desktops the archives also carry
``share/applications/leaf-hu-emulator.desktop`` and its icons under
``share/icons``. The binaries are ad-hoc signed on
macOS. The archives are built by
``.github/workflows/release.yml`` using ``scripts/clarion/package.sh``.

Running a unit
==============

``qemu-clarion`` is a small launcher. It reads the unit model from the
``PROD`` block of the NOR image, picks the emulator and machine for it, and
starts QEMU. You never pass ``-M`` or ``-drive`` yourself.

.. code-block:: shell

  qemu-clarion [-n] [--read-only] [--headless] [--dbgprint FILE] NOR [SD] [QEMU arguments...]

.. code-block:: shell

  build-release/qemu-clarion flash.bin                          # NOR only
  build-release/qemu-clarion flash.bin map-card.img             # NOR and SD card
  build-release/qemu-clarion --read-only flash.bin map-card.img # leave both files untouched
  build-release/qemu-clarion --headless flash.bin               # no window
  build-release/qemu-clarion --no-network flash.bin             # disable default TCU network
  build-release/qemu-clarion --dbgprint guest.log flash.bin     # capture guest debug output
  build-release/qemu-clarion -n flash.bin map-card.img          # print the QEMU command and exit

For QY8, the launcher provides a default QEMU user network to the built-in
TCU. Pass ``--no-network`` to disable it. An explicit ``-netdev`` suppresses
the default; connect a custom backend with ``-machine tcu-netdev=ID``.

.. list-table::
   :header-rows: 1

   * - Argument
     - Meaning
   * - ``NOR``
     - raw dump of the unit's NOR flash: 64 MiB for the QY8 units,
       8 MiB for QY7221NL
   * - ``SD``
     - optional raw image of the SD card for the front slot, including
       QY7221NL (SDHI0)
   * - ``--read-only``
     - open both images with ``snapshot=on``: guest writes go to temporary
       storage and the files do not change
   * - ``--headless``
     - run without a display window (``-nographic``)
   * - ``--dbgprint FILE``
     - record Windows CE debug output in FILE using the bundled plugin
   * - ``-n``
     - print the command line that would be run
   * - anything after the images
     - passed to QEMU unchanged, for example ``-machine dipsw=1``

**By default the guest writes to the images you pass**, as the real unit
writes to its flash and card, and those changes survive a restart. Work on
copies, or use ``--read-only``. Without ``--read-only`` the launcher refuses
an image it cannot write to.

What the launcher sets up unless you override it:

* a window title with the unit model and boot mode, for example
  ``Leaf HU Emulator MODEL: QY7221NL - DSW: 7`` (``-name``; your own
  ``-name`` is kept);
* a display window and the guest console on the terminal
  (``-serial mon:stdio``; ``Ctrl-A C`` switches to the QEMU monitor,
  ``Ctrl-A X`` quits). Passing your own ``-serial``, ``-display`` or
  ``-nographic`` turns this off;
* on macOS, a visible mouse pointer over the window
  (``-display cocoa,show-cursor=on``); a click is a touch;
* for QY7221NL, ``-icount shift=2``. That kernel reprograms its tick timer
  in a way that does not survive host-clock timing; pass your own
  ``-icount`` to change it.

The QY8 screen is not immediate: the consent screen appears after roughly
45 to 100 seconds, depending on the host.

Machine properties go in a ``-machine name=value`` argument and merge with
the machine the launcher selected. ``dipsw`` selects the boot mode on every
machine (``dipsw=1`` adds a step-by-step boot log on QY8). The
``clarion-qy8`` properties, serial port layout, pointer input, diagnostics
and the MIRROR renderer are described in
`docs/clarion/clarion-qy8.md <docs/clarion/clarion-qy8.md>`_; the
``clarion-qy7`` properties and its front-panel keys in
`docs/clarion/clarion-qy7.md <docs/clarion/clarion-qy7.md>`_.

QY7 GPS receiver
----------------

The QY7 machine has a time-only GPS receiver on SCIF7. Its date and time
come from QEMU's RTC, set with ``-rtc base=...``. By default, ``gps=on``
and ``gps-rollover=on`` emulate the receiver's 1024-week date rollover.
Set ``gps-rollover=off`` to send the RTC date unchanged. ``gps-status``
sets the status byte at offset ``+0x01`` in each receiver packet. The
default ``0x01`` lets the QY7 navigation process update its OBJ time from the packet;
value ``0x42`` prevents the guest driver from setting system time.

.. code-block:: shell

  build-release/qemu-clarion --read-only --headless qy7221nl-nor.bin map-card.img \
      -rtc base=2026-11-03T12:00:00 \
      -machine gps=on,gps-rollover=off,gps-status=0x01

Limitations
===========

* The PowerVR GPU is not modelled. GPU-rendered content reaches the window
  through a built-in software path (``render=cpu``, the default).
* Not modelled on QY8: the vehicle CAN bus beyond the controller itself,
  USB, I2C devices other than the touch controller.
* QY7221NL locks the SD card with the password from the ``PROD`` block at
  power-up (``paired-card=on``), as a card paired with the unit would be.
  Audio is not modelled: the micom reports audio off, so the audio source
  and volume keys have no visible effect and are not mapped yet. Watchdog
  reset is not modelled.

Relation to QEMU
================

The fork lives on the ``master`` branch and follows upstream QEMU; the
Clarion code is in ``hw/arm/clarion_qy8.c``, ``hw/sh4/clarion_qy7.c``, the
``clarion_*`` devices under ``hw/``, and ``contrib/clarion/``. Everything
else is unmodified QEMU: see https://www.qemu.org/ for its documentation
and https://gitlab.com/qemu-project/qemu for the source. QEMU is licensed
under the GNU General Public License, version 2 (see ``COPYING`` and
``LICENSE``).

This project is not affiliated with Nissan or Clarion.
