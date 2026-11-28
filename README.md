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
| `main/hh2027/badge_view.c` | The screen: the starfish board, one dot per LED, the panel of text beside it, and how a frame is put together (below). |
| `main/hh2027/hh_raster.h` | The rasteriser: rects, circles, lines and pixels written straight into the panel's RGB565 halfwords. Header-only, no pax-gfx. |
| `main/hh2027/ppa_layer.c` | A second framebuffer in PSRAM, and the one async PPA call that copies it onto the screen. |
| `main/hh2027/hh_text.h` | Hershey text: glyphs drawn as line segments instead of bitmap glyphs. |
| `main/hh2027/hh_glyphs.h` | The Hershey roman simplex table, generated -- see `tools/gen_hershey.py`. |
| `main/hh2027/badge_layout.h` | The board geometry, generated -- see `tools/gen_badge_view.py`. |
| `main/main.c` | The boundary between badge and Tanmatsu: keys, one frame of badge time per frame of screen, `badge.flash`, the debug console. |
| `main/testkit/` | The template's test kit (console listener, records, PNG capture), wired to this app's own verbs. |
| `tools/host/` | The same core without a screen: a soak runner and a tracing runner. |

## How a frame is put together

Almost none of the screen changes from frame to frame: the panel, the starfish
outline, the dim dot in every cell the scan is not lighting, the buttons at
rest and all the words. Drawing that every frame is what made a frame slow, so
it is drawn **once** into a back buffer (`main/hh2027/ppa_layer.c`: the same
format and byte order as the screen buffer, 128-byte aligned in PSRAM) and each
frame starts by handing that whole image to the PPA -- one
`ppa_do_scale_rotate_mirror()` with scale 1, rotation 0 and no alpha change,
submitted non-blocking, so 768 KB of pixel movement is the blitter's job
instead of the CPU's and it happens *while the emulated core runs*. Never a
`memcpy`: it is slower than the PPA, and it is the thing the CPU caches have to
be flushed and invalidated around.

Nothing in this app draws through pax-gfx. `main/hh2027/hh_raster.h` writes the
panel's RGB565 halfwords directly: ~150 `static inline` leaves, colours packed
once per primitive instead of once per pixel, filled shapes scanned column by
column so each run is contiguous memory under the panel's rotation. pax-gfx is
the right library for a screen that reshapes itself; for a handful of rects,
circles and lines drawn 30 times a second it charges per-pixel function
dispatch, float geometry through a 2D transform stack, and 32 bits a pixel
(1.5 MB of framebuffer and of PPA copy, per frame). This is the same thing
SynthEngine3D's `se_direct565.h` does for the 3D games.

There is no pax in the app at all now, not even in the headers: colour and
orientation are `hh_col_t` and `hh_orientation_t`, defined in `hh_raster.h`
next to the code that uses them, and `main.c` maps the driver's
`BSP_DISPLAY_ROTATION_*` onto the latter. `nm -u build/app.so | grep pax` is
empty: no pax-gfx function is linked, and no drawing code includes a pax
header. (`main/testkit/devtest.{c,h}` still speaks `pax_buf_t` -- it is
template code inherited from SynthEngine3D apps, it is not in
`CMakeLists.txt`, and this app's console lives in `main/main.c` instead.)

The screen buffers are the display driver's own, three of them, requested as
`16_565RGB` / `num_fbs = 3`, and they are flipped between like pages:
`present()` hands one to `esp_lcd_panel_draw_bitmap()`, which copies nothing --
it tells the panel which buffer to scan next -- and the driver's
`on_refresh_done` says which one the panel has let go of. A frame therefore
costs no copy out at all. With three buffers there is always one that is
neither being scanned nor queued, so the CPU never waits for the panel.

What the CPU draws per frame is only what actually moved: the lit cells of the
matrix, and a pressed button plus its `held:` line. Those go on the screen
buffer only -- the next copy from the back buffer wipes them, which is why the
back buffer keeps the buttons at rest.

The words are the one part of the back buffer that gets repainted, and not
every frame: the core is re-read five times a second (`PANEL_TEXT_US`) and, if
anything in it actually changed, only the status block is overpainted in the
back buffer and the layer is marked dirty so the next paste flushes it. Words
are Hershey glyphs (`main/hh2027/hh_text.h`), a few line segments each drawn by
`hh_line()` -- the built-in pax fonts are bitmaps that blend every pixel of
every glyph, which was the most expensive part of the old frame.

No PSRAM, no PPA client, or a pixel format the PPA cannot copy: the layer says
so once and every frame is drawn by hand instead. Same picture, slower frame,
never a broken one.

## The badge's clock, and why frames are paced

A frame here is 33 ms of *badge* time, which is what the badge asks its matrix
for. `badge_pace()` then moves the interpreter's cycles-per-instruction until
33 ms of badge time costs about 33 ms of wall time, so the emulated badge runs
on its own clock instead of as fast as the interpreter can feed it. `STATUS`
reports the value it settled on (`cpi`); `CPI <n>` on the console pins it,
which is what makes `WAIT` count badge time rather than host time.

The main loop charges the *whole* frame -- copy, interpretation, drawing and
hand-off -- to the pacer, because that is what a frame really costs. Charge
only the interpretation and the governor lets it take the entire 33 ms, the
drawing lands on top of it, and every frame ends up longer than the badge's
own frame: smooth-looking, but the badge running in slow motion.

What a frame is worth in badge time, and what that costs the interpreter, are
the same number seen from two ends. 33 ms of badge time is 1.58M badge cycles,
so a frame runs 1.58M / `cpi` interpreted instructions, and the governor's
fixed point is `cpi` = 48 / instructions-per-microsecond: 1M instructions a
second means `cpi` 48, 8M means 6, and only 48M feeds the badge's 48 MHz core
at `cpi` 1. `STATUS` reports both ends (`cpi`, `insns_frame`, `insns_per_s`),
so a slow screen reads as either "the interpreter is short" or "the frame is
expensive" instead of a guess. For scale, the host build (`make host`,
`work/hh_host --seconds 5`) runs this same interpreter at about 96M
instructions a second on a PC -- more than the badge's core needs, which is why
its `cpi` sits at its floor of 1 and badge time runs *ahead* of wall time there.

`cpi` sitting at its ceiling (`CPI_MAX`, 64) means frames are not keeping up:
the badge is running in slow motion, because 33 ms of badge time cost more than
33 ms of wall time. `STATUS` also reports where a frame's wall time went
(`main/main.c`), so that is a measurement instead of a guess: `blank_us` the
back-buffer copy queued, `interp_us` the RV32 interpreter, `log_us` the badge's
own debug bytes, `draw_us` the raster (including waiting for that copy),
`present_us` the cache flush and the page flip.

## Debug console

`main/testkit/debugcon.c` reads newline commands from USB-serial/JTAG. Besides
the kit's own `PING`/`EXIT`/`BADGELINK`, this app answers its own verbs, and
records come back as `@@SR-<KIND>@@ <json> @@<crc32>@@`:

| Command | What it does |
|---|---|
| `STATUS` | mode, state, running item, brightness, name, cycles, instructions, matrix rows, `cpi`, resets, standby, fault cause/pc, frame cost (`frame_us`, `fps`, `blank_us`, `interp_us`, `log_us`, `draw_us`, `present_us`), interpreter speed (`insns_frame`, `insns_per_s`). |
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

* The cache has to be dealt with *before* the PPA copy, not after it: what the
  CPU drew into the back buffer is written out of the cache, and the screen
  buffer's stale lines are dropped, before `ppa_do_scale_rotate_mirror()` is
  called. Skip the invalidation and the CPU later writes last frame's pixels
  back over the copy -- as scattered bits of last frame, which looks like a
  rendering bug and is not one.
* `on_refresh_done` only records which buffer the panel picked up; nothing ever
  waits for it. Waiting for vsync here would mean waiting for the *emulator's*
  idea of a refresh on the device and vice versa, and a stale record can only
  ever cost a skipped frame, never put the CPU and the panel in the same
  buffer.
* `hh_raster.h`'s orientation maths is its own (base index plus two pointer
  steps), not pax-gfx's. Nothing else touches these pixels -- not the PPA copy,
  which is a raw 1:1 copy of the raw layout, not the screenshot, which goes
  through `hh_get()` -- so it only has to be self-consistent.
* Cosmetic, from the rewrite: the panel rectangle has square corners now
  (`hh_rect`, no rounded-rect primitive), and the starfish outline is a plain
  1px `hh_line` polyline.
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
