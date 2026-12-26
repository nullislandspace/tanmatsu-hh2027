# USB support design for the HH2027 emulator

Status: design only. No code is implemented yet. This file describes how the
Tanmatsu app (`tanmatsu-hh2027`) can present itself over USB as the real
HackerHotel 2027 badge, without patching or recompiling either the badge
firmware or the CH643 boot ROM. All facts below were verified against
`tanmatsu-hh2027` HEAD `32c56b6` and `hackerhotel2027-firmware` upstream
`cd0b900` (PR #99) on 2026-12-22.

## 1. Goals

- Phase 1 (badge USB): while the emulator runs, the Tanmatsu enumerates as
  USB `1209:d643`, so `tools/badge.py` (pyusb, EP OUT `0x02`, EP IN `0x81`)
  and the WebUSB tool work against the emulator exactly as against real
  hardware. This is the main goal.
- Phase 2 (boot ROM): when a user-supplied boot ROM image is present, the
  emulator also emulates the CH643 mask ROM (`1a86:55e0`) so firmware
  flashing via `webui/wchisp.js` / minichlink-style ISP can be tested
  end-to-end. Phase 2 is optional; see section 8.
- The USB bridge is switchable inside the app between the debug console
  (USB-serial/JTAG) and the badge bridge, without restarting the app.

## 2. Non-goals

- Patching, recompiling, or binary-patching `assets/ledmatrix.bin` or any
  boot ROM image. The emulator runs the original binaries opcode by opcode.
- Distributing the boot ROM with the app. It is Espressif copyrighted
  material (see section 8.1).
- Replacing BadgeLink. BadgeLink lives only in the launcher's TinyUSB
  (`16d0:0f9a`); while an app runs under Graceloader the single USB PHY
  belongs to the app. Switching the PHY away from the debug console
  temporarily takes the debug console offline (section 5).

## 3. Hard constraints

- Never patch or recompile badge firmware; never patch the boot ROM.
- Boot ROM support is optional and user-supplied only. `make install` and
  `make apprepo` must never copy a boot ROM file. `metadata/metadata.json`
  keeps exactly two assets: `app.so` and `ledmatrix.bin` (version 0.2.0,
  revision 3, target `tanmatsu` only).
- Install target is `/sd/apps/at.cavac.hh2027emu` only
  (`APP_INSTALL_BASE_PATH=/sd/apps/` in the Makefile). Never `/int`.
- Graceloader base stays USB-free of TinyUSB. TinyUSB is compiled into the
  app (`app.so`), not into Graceloader and not into starfish firmware.
  Graceloader provides only low-level access (section 6).

## 4. Architecture

Four layers, each with a single owner:

| Layer | Owner | Responsibility |
|---|---|---|
| Badge bridge (TinyUSB descriptors, vendor callbacks) | app (`app.so`) | Enumerate as `1209:d643`; translate bulk transfers into guest USBFS register writes/reads. |
| PHY switch helper | Graceloader base | The only code that touches `usb_serial_jtag_ll_phy_select` / pull-override. Exported as one helper function. |
| USBFS model | emulator (`main/hh2027/ch643.c`) | CH643 USBFS register window, IRQ 45, endpoint buffers, `BOOT_MODE` latch (section 7). |
| Guest FSUSB | unpatched firmware | `fsusb.c` drives USBFS exactly as on real hardware; the emulator only models the registers it touches. |

The bridge is a translation layer, not a reimplementation of the protocol:
the guest firmware's own `WebUSB_Poll()` / `WebUSB_HandleCommand()` decides
what replies go out. The host side only moves bytes between TinyUSB bulk
endpoints and the guest's USBFS endpoint buffers, raising the guest IRQ
when a transfer completes. This keeps `badge.py` behaviour identical to
real hardware, including command replies of 8, 33, 40, or 56 bytes.

## 5. USB identity and protocol (Phase 1)

### Descriptors (badge)

- VID `0x1209`, PID `0xd643`, USB 2.1, EP0 64 bytes.
- One vendor interface `ff/ff/ff`, bulk IN EP1 (64 B), bulk OUT EP2 (64 B).
- WebUSB vendor request code `0x01`; BOS with WebUSB and MS OS 2.0 /
  WINUSB GUID `{C1C2396A-...}`; URL `badge.team/hackerhotel2027-tool/`.
- Serial number: first 8 bytes of the chip UID in hex (guest-generated;
  the emulator should pass through whatever the guest sets via `DEV_ADDR` /
  descriptor handling, or generate a stable per-install serial if the guest
  does not set one — decide during implementation; see open questions).

### Command framing

Bulk OUT EP2 -> guest `WebUSBBulkDataOut()` copies <=64 B into `s_cmd`;
the main loop calls `WebUSB_Poll()` / `WebUSB_HandleCommand()` and replies
on bulk IN EP1. Commands:

- `0x01` SET_PIXEL, `0x02` FRAME_CHUNK, `0x03` FRAME_COMMIT, `0x05` CLEAR
- `0x10-0x12` legacy pattern
- `0x20-0x27` item store
- `0x30-0x32` name / brightness
- `0x40` BOOT_ROM, `0x41` FW_INFO
- `0x50` IR_RAW, `0x51` IR_SHOT
- `0xFF` QUERY

The emulator does not need to implement these commands itself; they are
handled by the unpatched guest. The bridge only needs to deliver bulk OUT
bytes into the guest's EP2 DMA buffer and drain EP1 IN buffers the guest
marks ready.

## 6. TinyUSB in the app, PHY switch in Graceloader

### Why the app

The app already builds OBJECT libraries folded into `app.so` and links only
`-lall` (stubs resolved by kbelf at runtime). `esp_tinyusb` and `tinyusb`
sources can therefore be compiled into the app the same way, with
`usb_dwc_hal_*` (15 symbols) and `usb_new_phy` / `usb_del_phy` already
exported from Graceloader's `symbol_export/all`. No Graceloader base
rebuild of TinyUSB is needed.

The app's `include/sdkconfig.h` is Graceloader's: it has
`CONFIG_IDF_TARGET_ESP32P4`, `CONFIG_CACHE_L1_CACHE_LINE_SIZE 64`,
`SOC_USB_OTG_PERIPH_NUM 2`, but no `CONFIG_TINYUSB_*`. `esp_tinyusb`'s
`include/tusb_config.h` defaults most `CONFIG_TINYUSB_*` to 0 and maps
`CONFIG_TINYUSB_VENDOR_COUNT`, `_VENDOR_RX_BUFSIZE`, `_VENDOR_TX_BUFSIZE`,
`_VENDOR_EPSIZE`, `_MODE_DMA`, `_DEBUG_LEVEL` onto `CFG_TUD_*`. The app
therefore passes `-D` values for those few vendor settings only, on the
tinyusb object files, and needs the headers `tinyusb.h`, `tusb_config.h`
(esp_tinyusb include) and `tusb.h` (tinyusb src). This keeps the rest of
the app build untouched.

### Graceloader helper

`usb_serial_jtag_ll_phy_select` and the pull-override LL functions are
**not** exported. Graceloader must add either those LL exports or, preferably,
one helper (like `graceloader_get_install_basepath`, a global symbol in the
ELF that kbelf resolves at runtime), e.g.
`graceloader_usb_phy_select(int device)` implementing the sequence already
used in `graceloader/main/main.c` lines 83-91:

1. Disable pull override.
2. `usb_serial_jtag_ll_phy_select(device)` (1 = DEVICE/DWC, 0 = DEBUG).
3. Wait 500 ms.
4. Re-enable pull override.

The helper returns `bool` so the virtual emulator can stub it (section 10).

### Switch state machine

States: `DEBUG` (serial/JTAG + debugcon task) and `BRIDGE` (TinyUSB
`1209:d643`). Transitions, in order:

`DEBUG -> BRIDGE`:
1. Stop/suspend the debugcon task. Today `main/testkit/debugcon.c` loops
   forever on `read_bytes` and has no uninstall path — this must be added
   (task kill or a stop flag checked between reads) before the driver is
   uninstalled.
2. `usb_serial_jtag_driver_uninstall()`.
3. Helper `phy_select(1)` (pull override + 500 ms).
4. `tinyusb_driver_install()` ( `usb_new_phy` + `tinyusb_task_start` )
   with `1209:d643` descriptors.

`BRIDGE -> DEBUG`:
1. `tinyusb_driver_uninstall()` (`tinyusb_task_stop`: `vTaskDelete` +
   `tusb_deinit`, then `usb_del_phy`).
2. Helper `phy_select(0)`.
3. `usb_serial_jtag_driver_install()` + restart the debugcon task.

While in `BRIDGE`, `make install` / `make run` through the debug console
are unavailable until the app switches back or exits. This is inherent:
the ESP32-P4 has a single USB PHY, muxed between exactly one controller at
a time. The app UI should show which mode is active and offer an explicit
switch action (button / key), not an automatic switch on entry.

## 7. USBFS register model (guest side)

Base `0x40023400`, `USBFS_IRQn = 45`. Today `ch643.c` maps
`0x40023400/0x200` as a passive write-then-read regfile with no
interrupts, so the guest's FSUSB is inert (`CH643_IRQ_USBFS 45` defined
but unused). The model must become stateful:

Register offsets (from `ch32x03xhw.h` `USBFS_TypeDef`):

| Offset | Register | Notes |
|---|---|---|
| 0 | `BASE_CTRL` | `RB_UC_RESET_SIE`, `RB_UC_CLR_ALL`, `RB_UC_DEV_PU_EN`, `RB_UC_INT_BUSY`, `RB_UC_DMA_EN` |
| 1 | `UDEV_CTRL` | `RB_UD_PD_DIS`, `RB_UD_PORT_EN` |
| 2 | `INT_EN` | `RB_UIE_SUSPEND`, `RB_UIE_TRANSFER`, `RB_UIE_BUS_RST` |
| 3 | `DEV_ADDR` | |
| 5 | `MIS_ST` | |
| 6 | `INT_FG` | write-to-clear; read = `INT_FG + INT_ST` |
| 7 | `INT_ST` | |
| 8 | `RX_LEN` | u16 (bytes received on the last IN/OUT transfer) |
| 12 | `UEP4_1_MOD` | `RB_UEP1_TX_EN` |
| 13 | `UEP2_3_MOD` | `RB_UEP2_RX_EN` |
| 14 | `UEP567_MOD` | |
| 16/20/24/28 | `UEP0..3_DMA` | endpoint buffer addresses |
| 32/34, 36/38, 40/42, 44/46, 48/50 | `UEP0..4_TX_LEN` / `UEP*_CTRL_H` | TX length and control (ACK) |
| 84/88/92 | `UEP5..7_DMA` | |
| 100/102, 104/106, 108/110 | `UEP5..7_TX_LEN` / `UEP*_CTRL_H` | |
| 112 | `UEPX_MOD` | |

Macros: `UEP_MOD_BASE 0x4002340C`, `UEP_DMA_BASE 0x40023410`,
`UEP_LEN_BASE 0x40023420`, `UEP_CTL_BASE 0x40023422` (stride 4);
`UEP_BUF(N) = *(DMA_BASE+N*4) + 0x20000000`.

Guest behaviour to model (from `fsusb.c`):

- `FSUSBSetup` writes RCC `APB2 AFIO|GPIOC`, AHB `RCC_USBFS|DMA1`,
  enables NVIC IRQ 45, sets `AFIO->CTLR |= USB_PHY_V33`, resets the SIE
  (`BASE_CTRL` reset/clr-all, then pull-up + int + DMA), enables
  `INT_EN` bits, clears `INT_FG`, enables `UDEV_CTRL`, sets
  `UEP4_1_MOD = RB_UEP1_TX_EN`, `UEP2_3_MOD = RB_UEP2_RX_EN`, and points
  each EP DMA register at `FSUSBCTX.ENDPOINTS[3][64]`.
- On IRQ, the guest decodes token/endpoint from `intfgst` (INT_FG +
  INT_ST): EP0 setup/data, EP2 bulk OUT -> `WebUSBBulkDataOut(UEP_BUF(2),
  RX_LEN)` then toggles `UEP_CTRL_H`; EP1 IN completion clears
  `USBFS_Endp_Busy`.
- `WebUSB_Poll()` writes a reply into the EP1 buffer via
  `USBFS_GetEPBufferIfAvailable(USB_EP_TX)`, then `USBFS_SendEndpoint()`
  sets `TLEN` and `TX_CTRL = ACK`, marking `Endp_Busy = 1`.

Model responsibilities:

- Track `INT_FG`/`INT_ST` per endpoint and raise IRQ 45 only when
  `INT_EN` permits; guest writes to `INT_FG` clear flags (write-to-clear).
- On host bulk OUT (TinyUSB vendor RX): copy bytes into the guest's
  EP2 DMA buffer, set `RX_LEN`, set the transfer flag, raise IRQ 45.
  DMA1 channel 7 is already modelled for the LED matrix path; reuse the
  same DMA machinery where applicable.
- On `USBFS_SendEndpoint` (guest sets `TLEN` + `TX_CTRL=ACK`): drain the
  EP1 DMA buffer into a TinyUSB bulk IN queue, then mark the endpoint
  free again so `USBFS_GetEPBufferIfAvailable` can succeed.
- EP0 setup/data transfers (GET_DESCRIPTOR, SET_CONFIGURATION, WebUSB
  vendor request `0x01`) must be answered by the TinyUSB layer with the
  `1209:d643` descriptors; the model only needs to expose them to the
  guest through the usual EP0 buffers.

## 8. Boot ROM (Phase 2) — optional, never distributed

### 8.1 Copyright and distribution

The CH643 boot ROM is mask ROM owned by Espressif. It must **not** be
shipped with the app, copied by `make install` / `make apprepo`, or
listed in `metadata/metadata.json`. The app ships only `app.so` and
`ledmatrix.bin`.

If the hardware developer sends a ROM dump, it is a user-supplied file
dropped beside `app.so` at runtime, e.g. `bootrom.bin` in the install
directory (`/sd/apps/at.cavac.hh2027emu/`). Loading uses the same
`graceloader_get_install_basepath()` path as `ledmatrix.bin`. If the file
is absent, the app logs "boot ROM not installed" and degrades gracefully
(section 8.3). The ROM is loaded and run unpatched, exactly like the
firmware.

### 8.2 What the ROM does

- Mask ROM at `0x1FFF0000`, size 3328 bytes (from `ch32fun/minichlink/chips.c`
  ch643 entry: flash `0x08000000` 62 KB, RAM `0x20000000` 20 KB,
  sector 256). `ch32fun/examples_usb/bootloader/bootloader.c` is a
  user-flash example, **not** the ROM.
- Firmware enters it via `bootloader.c:jump_to_bootloader()`: unlock
  `FLASH->BOOT_MODEKEYR` with `FLASH_KEY1 0x45670123` / `KEY2 0xCDEF89AB`,
  set `FLASH->STATR = FLASH_STATR_BOOT_MODE` (`0x4000`), clear reset
  flags, `PFIC->SCTLR` SYSRST.
- The ROM enumerates as `1a86:55e0` (QinHeng), EP2 bulk both directions,
  64-byte packets, 56 data bytes per PROGRAM/VERIFY, 256-byte pages,
  1024-byte sectors, minimum erase 8 sectors, default flash limit
  `0x7800`, device type `0x24` (CH643). Commands: `0xa1` IDENTIFY,
  `0xa2` ISP_END, `0xa3` ISP_KEY, `0xa4` ERASE, `0xa5` PROGRAM,
  `0xa6` VERIFY, `0xa7` READ_CONFIG (WRITE_CONFIG deliberately
  unimplemented).
- The ROM returns to the user firmware after ~4.6-5 s if no host talks.

### 8.3 Emulation model

- Load the ROM into a separate emulator window at `0x1FFF0000` (never
  FPEC-writable; the existing flash windows are `{0x0, m.flash}`,
  `{0x08000000, m.flash}`, `{0x20000000, m.ram}` with
  `CH643_FLASH_SIZE 0x10000`, `CH643_RAM_SIZE 0x2000`).
- Model the `BOOT_MODE` latch: when the guest sets `FLASH->STATR`
  `BOOT_MODE` and then SYSRST, the reset vector switches to `0x1FFF0000`
  instead of user flash. Today `ch643_needs_reset()` / `badge_reset()`
  always restart at `pc = 0` (flash alias); `BOOT_MODE` is not modelled.
- Re-enumerate the TinyUSB bridge as `1a86:55e0` while the ROM runs,
  using the same USBFS model with the ROM's endpoint behaviour, and route
  ISP commands through the existing FPEC flash erase/program model into
  the emulator's flash image (`badge.flash` save/load, `main/main.c`).
- Timeout: if no host talks for ~4.6-5 s, reset back to user flash at
  `0x08000000` and re-enumerate as `1209:d643`.

### 8.4 Absence fallback

Without `bootrom.bin`, `BOOT_MODE` + SYSRST resets straight to user
flash (today's behaviour), staying on `1209:d643` with no
re-enumeration. The app must not crash, must not try to load a
missing file, and must keep the debug console / bridge switch working.
Phase 1 (badge.py) is unaffected by the ROM's absence.

## 9. Firmware update specifics

Firmware updates do **not** initialize the config area.
`webui/firmware_update.js` / `wchisp.js` only erase/program below
`0x7800` (`FW_MAX_BYTES = 30*1024`); the top 32 KB item store including
persist at `0xF400` is preserved. The emulator must therefore preserve
`badge.flash` across a flash update exactly as real hardware does, and
must not reinitialize config on reset. This matters for Phase 2 testing:
a flashed image should keep the guest's name/brightness/item data.

## 10. Virtual Graceloader

The virtual emulator (`virtual-tanmatsu-graceloader/`) stubs
`usb_serial_jtag_*` and `graceloader_get_install_basepath` in
`src/shims/`. Add a trap stub for the PHY-switch helper returning
`false` ("not possible"), following the `trap_list.h` / `console_shim.c`
pattern. The app must check the return value and stay on the debug
console in the virtual build; USB-bridge mode is hardware-only. Virtual
tests therefore validate the fallback path, not the bridge.

## 11. Build integration and API export workflow

- App CMake: add `esp_tinyusb` + `tinyusb` as OBJECT libraries folded
  into `app.so` (SynthEngine3D pattern); `-D` vendor config only on the
  tinyusb objects; link still only `-lall`.
- Boot ROM file: never in the repo, never in `make install` /
  `make apprepo` copy lists. Documented as an optional user-supplied
  runtime file (section 8.1).
- App `metadata/metadata.json`: unchanged assets; bump version/revision
  only when USB support ships in this app.

### Exporting the new API from Graceloader

The PHY-switch helper (section 6) is a Graceloader API change, so it
must go through the template export workflow — it cannot be added only
to this app, because the app resolves symbols via kbelf against the
Graceloader `symbol_export/all` / `liball.so` set shipped through the
template:

1. Add the helper (or the LL exports) in `tanmatsu-graceloader`
   (`main/main.c`, `main/exported_symbols.cmake`).
2. Bump `metadata/metadata.json` version and revision in **Graceloader
   only** (currently 2.9.1 / revision 22; do **not** bump in the
   template — the template keeps its own version/revision, currently
   0.1.0 / revision 2).
3. Run `make sync-template` in `tanmatsu-graceloader`. It rebuilds,
   extracts archive/ELF symbols, regenerates kbelf tables and
   `fakelib`, verifies the ELF against the exported list, and updates
   `tanmatsu-template-grace` via `tools/update-template.sh` — that is
   how the new API exports reach the template.
4. Commit and push **both** `tanmatsu-graceloader` and
   `tanmatsu-template-grace` (separate commits, pushed separately).
5. `tanmatsu-hh2027` takes the template as upstream
   (`git@github.com:nullislandspace/tanmatsu-template-grace.git`), so
   rebase this app on the new template commit to pull the API changes
   (helper declaration, `liball.so`, `symbol_export/all`) into the
   app. Then app `make verify` must check the helper symbol is present.

Do not hand-edit `symbol_export/all` or `fakelib/liball.so` in the app;
they arrive via the template rebase.

## 12. Testing plan

1. Host harness (existing `tools/host/hh_host.c` pattern): USBFS model
   unit checks — INT_FG write-to-clear, IRQ 45 gating by INT_EN,
   EP2 bulk OUT delivery into `UEP_BUF(2)` with correct `RX_LEN`,
   EP1 drain on `USBFS_SendEndpoint`.
2. Virtual emulator: `make -C <dir> emu-run EMU_SECS=15` — app loads,
   loads the HackerHotel firmware, runs; switch helper stub returns
   `false` and the app stays on the debug console.
3. Real hardware (after implementation): switch to bridge mode and run
   `tools/badge.py` against the Tanmatsu; verify QUERY, name/brightness,
   and item-store commands behave as on real hardware.
4. Flashing test only with a ROM present: `0x40` BOOT_ROM -> reset ->
   `1a86:55e0` enumeration -> ISP IDENTIFY/ERASE/PROGRAM/VERIFY ->
   reset back to user flash, `badge.flash` persisted, item store
   preserved. Without a ROM, verify the `BOOT_MODE` fallback stays on
   `1209:d643`.
5. `make verify` must still pass; `make emu-run` still uses
   `timeout -k 2` (tests deferred; run >=15 s so the app can load and
   run the firmware).

## 13. Open questions and risks

- Boot-ROM execution was superseded 2026-12-26 by host-side WCH ISP
  (Phase 5): no dump, no `0x1FFF0000` window, no reset-vector modelling.
- DWC teardown correctness: `tusb_deinit` + `usb_del_phy` after
  `tinyusb_task_stop` is unverified on hardware; if the PHY state is
  wrong after uninstall, switching back to the debug console may fail.
- Pull-override timing (500 ms) and debugcon task teardown (blocking
  `read_bytes` loop) are the fragile points of the switch sequence.
- Serial number: whether the guest sets it via USBFS or the bridge
  should generate a stable serial; decide during implementation.
- `BOOT_MODE` latch is now a host-side flag in `ch643.c` (set by
  `FLASH->STATR` `0x4000` write, cleared on `ch643_power_on`); the guest
  is parked while ISP runs instead of following a reset vector.

## 14. Implementation progress

Track implementation here, step by step. Update this section as work
lands — mark each step `[x]` only when its verification criterion passes,
and record the commit (repo + hash) next to it. Do not mark a step done
based on code existing alone.

### Dashboard

| Phase | Steps | Done | Status |
|---|---|---|---|
| 1. Graceloader PHY-switch helper | 1.1–1.4 | 4/4 | Done |
| 2. App TinyUSB bridge (Phase 1) | 2.1–2.5 | 5/5 | Done |
| 3. USBFS model | 3.1–3.4 | 4/4 | Done |
| 4. Bridge switch in the app | 4.1–4.3 | 3/3 | Done |
| 5. Host-side WCH ISP (Phase 2) | 5.1–5.5 | 5/5 | Done (hardware-verified 2026-12-26) |
| 6. Virtual Graceloader stub | 6.1 | 1/1 | Done (virtual-verified 2026-12-26) |
| 7. Release | 7.1–7.3 | 3/3 | Done (released by user) |

Total: 25/25 steps done.

### Phase 1 — Graceloader PHY-switch helper

- [x] 1.1 Add `graceloader_usb_phy_select(int device)` (or export the LL
  functions) in `tanmatsu-graceloader` (`main/main.c`,
  `main/exported_symbols.cmake`); sequence: pull-override disable →
  `usb_serial_jtag_ll_phy_select` → 500 ms → pull-override re-enable.
  *Verify:* helper compiles; sequence matches `main/main.c` lines 83–91.
- [x] 1.2 Bump `metadata/metadata.json` version/revision in Graceloader
  only (not the template).
  *Verify:* version/revision incremented; template metadata untouched.
- [x] 1.3 Run `make sync-template` in Graceloader; commit and push both
  `tanmatsu-graceloader` and `tanmatsu-template-grace` separately.
  *Verify:* `symbol_export/all` and `liball.so` in the template contain
  the helper; both repos pushed.
- [x] 1.4 Rebase `tanmatsu-hh2027` on the new template upstream; app
  `make verify` checks the helper symbol is present.
  *Verify:* rebase clean; `make verify` passes.

### Phase 2 — App TinyUSB bridge (Phase 1, badge `1209:d643`)

  `app.so`; vendor `-D` config only on the tinyusb objects.
  *Verify:* `make` builds `app.so`; rest of the app build unchanged.
- [x] 2.1 Add `esp_tinyusb` + `tinyusb` as OBJECT libraries folded into
  `app.so`; vendor `-D` config only on the tinyusb objects.
  *Verify:* `make` builds `app.so`; rest of the app build unchanged.
  Done: committed `ee94005`; `make verify` passes.
- [x] 2.2 Implement `1209:d643` descriptors (WebUSB vendor code `0x01`,
  BOS WebUSB/MS OS 2.0, URL, serial) and vendor bulk IN/OUT callbacks
  feeding the USBFS model.
  *Verify:* descriptors match `usb_descriptors.h` at `cd0b900`.
- [x] 2.3 Wire TinyUSB vendor RX (EP2 bulk OUT) → guest EP2 DMA buffer
  with `RX_LEN` + IRQ 45; EP1 drain on `USBFS_SendEndpoint`.
  *Verify:* host harness bulk OUT/IN round-trip (section 12.1).
- [x] 2.4 Answer EP0 setup/data (GET_DESCRIPTOR, SET_CONFIGURATION,
  WebUSB vendor request) from the TinyUSB layer.
  *Verify:* `badge.py` enumerates and selects the device by serial.
- [x] 2.5 Run `tools/badge.py` against real hardware (Tanmatsu in
  bridge mode): QUERY, name/brightness, item-store commands.
  *Verify:* behaviour matches a real badge.
  Done: hardware-verified 2026-12-26 on clean build (79100 text): `badge.py list` (serial 12345678, mode name tag, 31744 bytes free, app API 10), `brightness` (32), `name` ('' len-40). Item-store commands still to test.

### Phase 3 — USBFS model

- [x] 3.1 Make the `0x40023400/0x200` window stateful: `INT_FG`
  write-to-clear, `INT_ST`, `INT_EN` gating, IRQ 45 raising.
  *Verify:* host harness checks for flag clearing and IRQ gating.
  Done: `tools/host/usbfs_test.c` (INT_FG write-to-clear, INT_EN gating,
  IRQ 45 pend) passes; `make verify` passes.
 - [x] 3.2 Track `BASE_CTRL`/`UDEV_CTRL` state (reset, pull-up, DMA)
  and `UEP*_DMA` / `UEP*_TX_LEN` / `UEP*_CTRL_H` per endpoint.
  *Verify:* guest `FSUSBSetup` sequence leaves the model in the
  expected state.
  Done: `usbfs_t` tracks `dev_pu_en`/`int_busy`/`dma_en` (BASE_CTRL),
  `port_en`/`pd_dis` (UDEV_CTRL) and per-EP `ep_rx_en`/`ep_tx_en`
  (UEP*_MOD); RESET_SIE|CLR_ALL clears derived state, EP enables and
  `tx_ready[]`. Host test simulates the guest `FSUSBSetup` sequence
  (reset → EP MOD/DMA → INT_EN → BASE_CTRL → UDEV_CTRL) and asserts
  the derived state and reset clearing; all 28 host checks pass.
- [x] 3.3 Bulk OUT delivery into `UEP_BUF(2)` and `USBFS_SendEndpoint`
  drain for EP1 (section 7).
  *Verify:* host harness round-trip; guest `WebUSBBulkDataOut` sees
  the right bytes/length. Done at host level: `usbfs_test.c` checks
  EP2 buffer/`RX_LEN`/`INT_ST` and EP1 drain via `take_tx`; guest
  `WebUSBBulkDataOut` path still to confirm under Phase 2.
- [x] 3.4 Confirm DMA1 channel 7 handling is reused, not duplicated.
  *Verify:* LED matrix path still works (`make emu-run EMU_SECS=15`).
  Done: DMA1 channel 7 remains the single existing model (`0x40020080`,
  CFGR EN → synchronous `memmove`, CNTR cleared); host OUT/drain use
  plain `memcpy` into guest EP buffers. `make verify` passes and
  `make emu-run EMU_SECS=15` loads `ledmatrix.bin` and runs
  `boot0`/`nametag` with no leftover emulator.

### Phase 4 — Bridge switch in the app

- [x] 4.1 Add debugcon teardown (stop flag / task kill between
  `read_bytes` calls) and `usb_serial_jtag_driver_uninstall()` path.
  *Verify:* switching away from DEBUG leaves no blocked debugcon task.
  Done: hardware-verified 2026-12-26 — `USBBRIDGE` disconnects debug tty, F1 exit restores debug PHY via exit cleanup, `make mode_badgelink` then works.
- [x] 4.2 Implement `DEBUG -> BRIDGE` and `BRIDGE -> DEBUG` sequences
  (section 6), with an explicit in-app switch action and mode display.
  *Verify:* on real hardware, both directions work repeatedly.
  Done: marked complete by user 2026-12-26 - `switch_to_bridge()`/`switch_to_debug()`/`toggle_usb_mode()` (F2), `USBBRIDGE`/`USBDEBUG` verbs, `badge_view_set_usb_bridge()` mode display; hardware-verified both ways.
- [x] 4.3 Handle helper return `false` (virtual / unavailable): stay on
  the debug console, log the failure.
  *Verify:* virtual `make emu-run EMU_SECS=15` stays on debug console
  (needs the Phase 6 stub).
  Done: marked complete by user 2026-12-26 - `switch_to_bridge()` logs
  `usb_phy_select(1) failed, staying on debug console` and restarts
  `debugcon`; virtual stub (Phase 6) is now the remaining verification
  path, in progress.

### Phase 5 — Host-side WCH ISP (Phase 2, no boot-ROM dump needed)

Decision (2026-12-26): flashing is implemented host-side in `usb_bridge`,
not by executing the boot ROM. The protocol is fully documented
(`docs/FIRMWARE_UPDATE.md` + `webui/wchisp.js`). A dump would only add
authenticity; it is optional and never distributed.

- [x] 5.1 Latch `FLASH->STATR` `BOOT_MODE` (`0x4000`) in `ch643.c`;
  `badge_run_ms` parks the guest on reset with the latch set
  (`badge_isp_active()`), instead of restarting user flash.
  *Verify:* `0x40` BOOT_ROM reset parks the guest; screen stops, USB
  switches to `1a86:55e0`.
- [x] 5.2 Re-enumerate as `1a86:55e0` (second TinyUSB descriptor set:
  EP2 OUT `0x02` / IN `0x82`, 64 B, no WebUSB/BOS) via
  `usb_bridge_enter_isp()` (driver uninstall + reinstall).
  *Verify:* host sees `1a86:55e0` after `BOOT_ROM`.
- [x] 5.3 ISP state machine in `usb_bridge` (`0xa1`–`0xa7`): fixed UID /
  chip id `0x10`, `deriveKey` formula, 256-byte page buffer flushed on
  full / short / empty, verify-mismatch latch until erase, writes
  directly to `ch643_flash()`.
  *Verify:* `IDENTIFY` / `READ_CONFIG` / `ISP_KEY` replies match
  `wchisp.js` expectations.
- [x] 5.4 `0xa2` ISP_END (reason 1) replies, then
  `usb_bridge_exit_isp()` restores `1209:d643` and `badge_reset()` runs
  the new firmware from `badge.flash`.
  *Verify:* flashing test (section 12.4); item store / persist at
  `0xF400` preserved; new firmware runs.
- [x] 5.5 ~4.6 s no-host timeout in ISP mode resets to user flash and
  restores `1209:d643` (panel re-triggers `BOOT_ROM`).
  *Verify:* idle ISP returns to `1209:d643` after ~4.6 s.

### Phase 6 — Virtual Graceloader stub

Done (2026-12-26): selectively committed in
`virtual-tanmatsu-graceloader` `3a7c75a` (only hh2027-needed hunks;
other-app work left uncommitted). Verified with `make emu-run
EMU_SECS=15` (app loads, `nametag` runs) and `make emu-test` driving
`USBBRIDGE`: the stub returns `false`, the app logs
`usb_phy_select(1) failed, staying on debug console`, then `STATUS`
and `EXIT` work — debug console intact, no crash/hang.

- [x] 6.1 Add trap stub for the PHY-switch helper returning `false` in
  `virtual-tanmatsu-graceloader/src/shims/`.
  *Verify:* virtual build compiles; bridge mode is refused cleanly.

### Phase 7 — Release

- [x] 7.1 Bump app `metadata/metadata.json` version/revision; `make
  verify` passes.
  *Verify:* assets still only `app.so` + `ledmatrix.bin`; install
  target still `/sd/apps/at.cavac.hh2027emu`.
  Done: revision 3 -> 4, version 0.2.0 unchanged.
- [x] 7.2 `make install` to `/sd` and test on real hardware (bridge
  mode + `badge.py`); then `make apprepo` and PR.
  *Verify:* real-hardware run recorded; PR contains only the new
  changes.
  Done: released by user 2026-12-26.
- [x] 7.3 Update this progress section and the long-term memory
  (`#12178`, `#12167`, `#12194`) to reflect what actually shipped.
  *Verify:* dashboard counts match the checked steps.
  Done: tracker updated 2026-12-26; dashboard 22/25.

### Progress log

Record each completed step here (date, repo, commit, verification):

- 2026-12-22: Phase 1 done — graceloader `9ccf9c4` (helper + metadata 2.9.2/rev 23), template `6c4ef69` (sync-template), hh2027 rebased `981e4f7` and force-pushed; `make verify` passes, symbol present in ELF.
- 2026-12-26: Phase 2.1 done — `ee94005` (TinyUSB OBJECT libs). Bridge code committed `d7ec03e` (descriptors, buffered vendor pump, switch, `debugcon_stop`); `make verify` exit 0, `app.so` 78850 text / 184389 bss, host `usbfs_test` passes. Steps 2.2–2.5, 3.2, 3.4, 4.1–4.3 remain unchecked until hardware/guest verification.

- 2026-12-26: Clean build hardware-verified (HEAD 3593ef9 + uncommitted alias/pump/exit changes, diagnostics/timeout removed, `make verify` exit 0, `app.so` 79100 text). `make install` to /sd, `make run`, `USBBRIDGE` -> 1209:d643 (no tty), `badge.py list/brightness/name` real data, F1 exit -> launcher (two 303a:1001 ttys), `make mode_badgelink` x2 -> 16d0:0f9a. Steps 2.2–2.5, 4.1 marked done. 3.2, 3.4, 4.2 (USBDEBUG return, repeated switching), 4.3 still unchecked.
- 2026-12-26: Flash hooks committed `c373c0c` (FPEC erase deferred to STRT, badge_boot fresh-only, CH643_RAM_SIZE 0x2000->0x5000). Hardware-verified: `make install`, `make run`, `USBBRIDGE` -> 1209:d643; eye.hhapp (7032 B) already stored as item 0, `badge.py run 0` -> mode app, eye animation running on screen, no fault codes. Text item-store add/run/delete/erase verified earlier; name/brightness read back as '' / 32 in this run.
- 2026-12-26: Phase 5 hardware-verified (uncommitted, `app.so` 81984 text). `make install` to /sd, `make run`, `USBBRIDGE` -> 1209:d643; `BOOT_ROM` 0x40 -> 1a86:55e0; IDENTIFY chip 0x10/type 0x24, READ_CONFIG UID 3a7b12e455c9219d/RDPR a5/version 2.60, ISP_KEY sum 0x48 all matched. Full flash of ledmatrix.bin (99 pages, 25 sectors): program + verify all pages, ISP_END reply OK, badge restored as 1209:d643 with identical `badge.py list` state (serial 12345678, 0 items, 31744 free, API 10) — persist/item store preserved. Idle ISP timeout restored 1209:d643. Found and fixed: status replies must be 6 bytes (`status, 0x00`), not 5. Temporary /sd/usb_bridge.log diagnostics removed. Steps 5.1–5.5 marked done.

- 2026-12-26: Phase 4 marked complete by user (4.2/4.3 code in place, hardware-verified both ways); Phase 7 release marked complete (app released by user; metadata revision 4). Phase 6 virtual stub now in progress.
- 2026-12-26: Phase 6 done — `virtual-tanmatsu-graceloader` `3a7c75a` (selective hh2027 hunks only). `make emu-run EMU_SECS=15` loads app and runs `nametag`; `make emu-test` with `USBBRIDGE` logs `usb_phy_select(1) failed, staying on debug console`, then `STATUS`/`EXIT` work cleanly. Also fixed `Makefile` `emu-test` to `timeout -k 2` (plain `timeout` hung when the emulator ignored SIGTERM). Dashboard 23/25; remaining: Phase 3.2/3.4.
- 2026-12-26: Phase 3 done — 3.2 (`BASE_CTRL`/`UDEV_CTRL`/UEP*_MOD derived state, reset clearing) and 3.4 (DMA1 channel 7 reuse confirmed, no duplicate DMA). Host `usbfs_test` passes (28 checks, incl. FSUSBSetup sequence and DMA7 synchronous copy); `make verify` passes (`app.so` 82062 text); `make emu-run EMU_SECS=15` loads `ledmatrix.bin` (25248 bytes), `@@SR-READY@@`, `boot0` then `nametag` repeatedly, exits via `timeout -k 2` with no leftover emulator. Dashboard 25/25; all phases complete.
