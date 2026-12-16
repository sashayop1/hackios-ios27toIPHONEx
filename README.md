# HakiOS — Darwin 27 (iOS 27) on iPhone X (D221AP / Apple A11 Bionic T8015)

🌐 **English** | [Русский](README.ru.md)

![Co-authored with Antigravity (Google DeepMind / Gemini)](https://img.shields.io/badge/Co--authored%20with-Antigravity%20%28Google%20DeepMind%20%2F%20Gemini%29-4285F4?logo=googlegemini&logoColor=white)

Booting HakiOS XNU (`xnu-12377-hakios`) and real Darwin 27.2 (`24B119`) userspace through `SpringBoard` (Lock Screen & Home Screen) on a physical **iPhone X (`D221AP`, `T8015`)** via DFU + checkm8/palera1n + PongoOS + custom USB block device (`/dev/ublk0`).

## What Works
- **Stage 1 (`apple-d221`)**: Live A11 DeviceTree + PongoOS `hakios_helper.bin` (`test_mod.c`) + framebuffer console + `INIT SUMMARY`.
- **Stage 2 (`/dev/ublk0`)**: Synopsys DWC2 Slave/PIO USB Gadget (`0x1209:0x7580`) in [`patches/ublk.c`](patches/ublk.c) streaming `ios27/system27-prune.apfs` (4.30 GB) from `auto_boot.py` without touching internal NAND.
- **Physical Touchscreen (`apple_touch.c`)**:
  - Full power, clock, and reset bringup (`display-pmu` `0x2a` on `i2c3`, 24 MHz `PMGR_TOUCH_CTL`, `GPIO[33]` reset, `SPI1` Mode 0 MSB-first).
  - HBPP firmware upload (`C1R1FC0,2`) + HIDSPI `grape` wake sequence (`0x9d` / `0xbf` / `0xaf = 0x00`) compatible with both OEM `BCM15951` and aftermarket iPhone X screens.
  - Interrupt-gated (`aop-gpio[21]`) 2 MHz HIDSPI polling, dynamic `0xd9` sensor geometry (`6458 x 13977`), and live `0x43`/`0x44`/`0x45` multi-finger tracking streaming directly into `/dev/hakios-touch` (`hakios_touch_post()`).
- **A11 CPU Performance**: All 6 cores (`4E + 2P`) enabled with thermally safe APSC DVFS P-states (`a11_ecpu_ps=4`, `a11_pcpu_ps=5`).
- **Physical Buttons (`apple_smc.c`)**:
  - **Volume Up** (`gpio[59]`, active-low) and **Volume Down** (`gpio[58]`, active-low) via T8015 `/arm-io/gpio` (`0x233100000`).
  - **Side / Lock button** via direct Apple `spmi,gen0` (`0x235180700`) reads from Dialog `pmu,d2422` (`SID 0xf`, reg `0x1076`).
  - Streams hardware button press/release events directly into `/dev/hakios-touch` (`hakios_touch_post()`).
- **Darwin 27 Userspace**:
  - `arm64e` `LDAPR*` instruction emulation on A11 (`osfmk/arm64/a64emu.c`).
  - Multi-entry `exec_swap` + restore-less boot task stubs (`fsck`, `seputil`, `init_data_protection`, `mount`, `tzinit`).
  - `var.skel` + `persona.kb` initialization in `init.c` (`usermanagerd` / `launchd`).
  - Live USB console log (`0xC0/0x57` -> `ios27/ublk_console.log`), DT probe (`0xC0/0x5C` -> `ios27/dt_probe.txt`), and USB touch/button injection (`0x40/0x58..0x5B` -> `/dev/hakios-touch`).
  - `MiniIOMobileFramebuffer` (`depth=30`, `backlight=0`, `gpu=0`) reaching iOS 27 Lock Screen & Home Screen.

## Work in Progress
- USB charging current & battery gauge bringup (SMC / Tigris).
- Hardware GPU acceleration (Apple A11 `AGX G10P`; currently software rendering on CPU).
- Wi-Fi, audio, and backlight polish.

## Contents
- `auto_boot.py` — PongoOS loader, USB UBLK server, live log drain, and USB touch/button injector (`ios27/touch_cmd.txt`).
- `test_mod.c` / `hakios_helper.bin` — PongoOS helper module for kernel loading and DT setup.
- `patches/` — Source-level git diffs against `xnu-12377-hakios` (`xnu-12377-hakios.patch`), `repo` (`repo.patch`), `ublk.c`, and `apple-d221/` board DTS.
- `LICENSE` & `NOTICE` — Licensing information (MIT / APSL 2.0) and third-party attributions.
- *(No proprietary Apple IPSW files, firmware blobs, DeviceTrees, plists, or APFS disk images are included in this repository — all such artifacts are excluded via `.gitignore`.)*

## Usage
1. Build the XNU kernel from `xnu-12377-hakios` with `patches/xnu-12377-hakios.patch` applied, and place the compiled kernel at `ios27/mach.development.bcm2837`.
2. Legally obtain and prepare your own Darwin 27 rootfs image (`ios27/system27-prune.apfs`), `ios27/flashboot.apfs`, and firmware blobs (`d221_touch.bin`, `d221_agx.bin`) from official Apple software for your own device.
3. Put iPhone X (`D221AP`) into DFU mode.
4. Run:
   ```bash
   python3 auto_boot.py
   ```
5. Optional USB touch/button injection while running — write commands to `ios27/touch_cmd.txt`:
   - `swipe 32768 63000 32768 15000 500`
   - `tap 32768 32768`
   - `volup` / `voldown` / `lock`

## Legal Disclaimer & Licensing
- **Educational & Research Purpose Only**: This is an independent, non-commercial educational and operating system interoperability / security research project. Use it **only on hardware that you personally own**.
- **No Proprietary Apple Software Included**: This repository contains **only original source code, build scripts, and source-level patches**. It does **not** host, distribute, or provide links to any proprietary Apple IPSW files, firmware images, DeviceTrees, launchd plists, kernelcaches, or APFS system images.
- **No Affiliation / Trademarks**: This project is **not affiliated with, endorsed by, or sponsored by Apple Inc.** *Apple*, *iPhone*, *iOS*, *Darwin*, *XNU*, *APFS*, and *Metal* are trademarks or registered trademarks of Apple Inc.
- **Warranty**: Provided **"AS IS"** without warranty of any kind. Modifying bootloaders or booting experimental kernels carries inherent risk to your device.
- **Licenses**:
  - Original code & scripts: **MIT License** (see [`LICENSE`](LICENSE)).
  - XNU kernel patches (`patches/xnu-12377-hakios.patch`, `patches/ublk.c`): **Apple Public Source License (APSL) 2.0**.
  - Third-party attributions & full license breakdown: see [`NOTICE`](NOTICE).

## Authors & Developers
- **[@sashayop1](https://github.com/sashayop1) / [@kentexno](https://github.com/kentexno)** — Author, hardware testing & maintainer
- **Antigravity (Google DeepMind / Gemini)** — Author / AI Co-Developer (XNU kernel porting, `apple_touch.c` / `apple_smc.c` / `apple_agx.c` drivers, reverse engineering & automation)
