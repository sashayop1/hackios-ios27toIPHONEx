# HakiOS — Darwin 27 (iOS 27) on iPhone X (D221AP / Apple A11 Bionic T8015)

Booting HakiOS XNU (`xnu-12377-hakios`) and real Darwin 27.2 (`24B119`) userspace through `SpringBoard` (Lock Screen & Home Screen) on a real **iPhone X (`D221AP`, `T8015`)** via DFU + checkm8/palera1n + PongoOS + custom USB block device (`/dev/ublk0`).

## What Works
- **Stage 1 (`apple-d221`)**: Live A11 DeviceTree + PongoOS `hakios_helper.bin` (`test_mod.c`) + framebuffer console + `INIT SUMMARY`.
- **Stage 2 (`/dev/ublk0`)**: Synopsys DWC2 Slave/PIO USB Gadget (`0x1209:0x7580`) in [`patches/ublk.c`](patches/ublk.c) streaming `ios27/system27-prune.apfs` (4.30 GB) from `auto_boot.py` without touching internal NAND.
- **Darwin 27 Userspace**:
  - `arm64e` `LDAPR*` instruction emulation on A11 (`osfmk/arm64/a64emu.c`).
  - Multi-entry `exec_swap` + restore-less boot task stubs (`fsck`, `seputil`, `init_data_protection`, `mount`, `tzinit`).
  - `var.skel` + `persona.kb` initialization in `init.c` (`usermanagerd` / `launchd`).
  - Live USB console log (`0xC0/0x57` -> `ios27/ublk_console.log`), DT probe (`0xC0/0x5C` -> `ios27/dt_probe.txt`), and USB touch/button injection (`0x40/0x58..0x5B` -> `/dev/hakios-touch`).
  - Hardware physical buttons driver on `/arm-io/aop-gpio` (`Power`, `Vol+`, `Vol-`) via `/buttons` DT pins.
  - `MiniIOMobileFramebuffer` (`depth=30`, `backlight=0`, `gpu=0`) reaching iOS 27 Lock Screen & Home Screen.

## Contents
- `auto_boot.py` — PongoOS loader, USB UBLK server, live log drain, and USB touch/button injector (`ios27/touch_cmd.txt`).
- `test_mod.c` / `hakios_helper.bin` — PongoOS helper module for kernel loading and DT setup.
- `patches/` — Git diffs against `xnu-12377-hakios` (`xnu-12377-hakios.patch`), `repo` (`repo.patch`), `ublk.c`, and `apple-d221/` board DTS.
- `ios27/flashboot-tree/`, `ios27/flashboot.apfs`, `ios27/mach.development.bcm2837`, `ios27/hakios_helper.bin`, `ios27/dt_probe.txt`.

## Usage
1. Place the pruned Darwin 27 rootfs image at `ios27/system27-prune.apfs` (not included due to 4.3 GB size).
2. Put iPhone X (`D221AP`) into DFU mode.
3. Run:
   ```bash
   python3 auto_boot.py
   ```
4. To inject USB touch/buttons while running, write commands to `ios27/touch_cmd.txt`:
   - `swipe 32768 63000 32768 15000 500`
   - `tap 32768 32768`
   - `volup` / `voldown` / `lock`
