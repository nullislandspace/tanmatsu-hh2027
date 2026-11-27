# HackerHotel 2027, emulated

A Tanmatsu app that runs the HackerHotel 2027 badge inside the Tanmatsu.

The badge is a WCH CH643Q with a starfish-shaped LED matrix and four buttons.
This app does not reimplement what that badge does. It interprets the badge's
own firmware image -- `assets/ledmatrix.bin`, the same bytes a WCH-Link
flashes -- on the RV32 interpreter in `main/hh2027/rv32.c`, against a model of
the chip's peripherals, and paints the matrix it drives onto the Tanmatsu's
screen. The badge's main loop, its menu, its apps, its name tag and its
persist records all come out of that image.

**The image is never patched, relocated or recompiled.** It is read off the SD
card next to `app.so`, copied unchanged into emulated flash at the address the
boot ROM maps there, and executed opcode by opcode. A new badge revision is a
different file, not a different build.

## Running it

```sh
make install      # build, then upload to the Tanmatsu over BadgeLink
make run          # start it from the launcher
make emu-run      # build, stage and run in ../virtual-tanmatsu-graceloader
make emu-test     # the scripted runs in tools/emutests.txt, in the emulator
make host         # the badge core alone, on the host: work/hh_host, work/hh_trace
```

`make install` puts everything under **`/sd/apps/at.cavac.hh2027emu/`** -- not
`/int/apps/` -- because the app writes there too (its `badge.flash`) and
because `ledmatrix.bin` has to stay replaceable. That directory ends up with
`app.so`, `metadata.json`, the three icons and `ledmatrix.bin`; without the
last one the app says so on screen and leaves.

Buttons: the Tanmatsu's four navigation keys are the badge's four buttons --
A selects, B backs out (and brightens inside an app), C is previous, D is
next/dimmer. The Tanmatsu power key or `F1` leaves to the launcher.

`badge.flash` beside `app.so` is the badge's own 64 KB flash: what its
`store.c` and `persist.c` wrote last time is what the firmware reads at
power-on. It is mirrored to the card every 10 s and on exit. `make emu-install`
replaces the whole install directory, so every emulator run starts
factory-fresh; shots go to `/sd/hh2027/test/` instead, which survives.

## Where things are

| File | What |
|---|---|
| `assets/ledmatrix.bin` | The badge firmware, byte for byte, 29092 bytes. |
| `main/hh2027/rv32.c` | The RV32IM interpreter: instructions, CSR/exception handling, the cycle count. |
| `main/hh2027/ch643.c` | The chip: flash and RAM windows, GPIO and the button EXTI lines, the LEDPWM matrix, PFIC and IRQ delivery, the RCC reset path. |
| `main/hh2027/badge.c` | Power-on, the flash image in and out, what mode/name/brightness the badge is in, and the pace governor. |
| `main/hh2027/badge_view.c` | The screen: the starfish board, one dot per LED, the panel of text beside it. |
| `main/hh2027/badge_layout.h` | The board geometry, generated -- see `tools/gen_badge_view.py`. |
| `main/main.c` | The boundary between badge and Tanmatsu: keys, one frame of badge time per frame of screen, `badge.flash`, the debug console. |
| `main/testkit/` | The template's test kit (console listener, records, PNG capture), wired to this app's own verbs. |
| `tools/host/` | The same core without a screen: a soak runner and a tracing runner. |

## The badge's clock, and why frames are paced

A frame here is 33 ms of *badge* time, which is what the badge asks its matrix
for. `badge_pace()` then moves the interpreter's cycles-per-instruction until
33 ms of badge time costs about 33 ms of wall time, so the emulated badge runs
on its own clock instead of as fast as the interpreter can feed it. `STATUS`
reports the value it settled on (`cpi`); `CPI <n>` on the console pins it,
which is what makes `WAIT` count badge time rather than host time.

## Debug console

`main/testkit/debugcon.c` reads newline commands from USB-serial/JTAG. Besides
the kit's own `PING`/`EXIT`/`BADGELINK`, this app answers its own verbs, and
records come back as `@@SR-<KIND>@@ <json> @@<crc32>@@`:

| Command | What it does |
|---|---|
| `STATUS` | mode, state, running item, brightness, name, cycles, instructions, matrix rows, `cpi`, resets, standby, fault cause/pc. |
| `WAIT <ms>` | run badge time in frame-sized slices. |
| `SHOT <name>` | draw the current badge state and write `/sd/hh2027/test/<name>.png`. |
| `KEY <1..4> <0\|1>` | press/release a badge button (1=A 2=C 3=B 4=D). |
| `CPI <n>` | pin cycles per instruction; `0` hands control back to the governor. |
| `RESET` / `SAVE` | power-cycle the badge / mirror its flash to the card now. |
| `EXIT` | leave to the launcher. |

`make emu-test` feeds `tools/emutests.txt`, one launch per line, `;` between
that launch's commands; everything printed goes to `results/emulator/latest.log`
and the shots to `$(EMU_SD)/hh2027/test/`.

## Gotchas worth knowing

* `pax_draw_thick_line()` is the one pax-gfx primitive that never calls
  `pax_orient_det_vec2f()`, so on a rotated framebuffer (the Tanmatsu's,
  `PAX_O_ROT_CW`) its output lands in unrotated physical space, 90 degrees off
  from every line, rect, arc and glyph. `badge_view.c` draws the board outline
  with `pax_draw_line()` for that reason.
* The interpreter models the chip, not a niceness guarantee: the firmware's
  `RCC_IRQHandler` does things a clean driver would not, and that is the
  firmware's business. Do not "fix" it here.
* One stray address the badge reads that this model does not answer,
  `0x1FFFF7E8` (end of the boot ROM's information block), is logged and
  ignored; it is a chip ID area the firmware pokes at.
* The build's `include/` shadows libc headers, so host tools use
  `-idirafter include`, never `-I include`.

## License

This software is under the [MIT license](https://opensource.org/license/mit). The MIT license allows others to build upon your work without restrictions while also making sure you retain your attribution.

(C) 2026 Rene Schickbauer
