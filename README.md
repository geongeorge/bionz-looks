# bionz-looks

In-camera Fujifilm/Kodak/Leica/Ricoh film simulations, custom on-screen HUD & 22-look Film Picker menu, and custom `.cube` LUT compiler for **Sony CXD4132 (BIONZ)** cameras — **verified live on Sony Cyber-shot DSC-RX100 II (`DSC-RX100M2`, firmware v1.10)**.

> **Status: Verified Live on Hardware (Live View LCD + 20MP JPEGs, `bad=0`).**
> **Only for the RX100 II (`DSC-RX100M2`) on firmware 1.10.** The original RX100 has an [experimental test version](docs/RX100_TEST.md) that nobody has run on a real camera yet. Have another Sony? [See the list](docs/SUPPORTED_CAMERAS.md) and [check your camera](docs/TEST_YOUR_CAMERA.md).
>
> **What it changes:** Sony's firmware is never replaced. The looks themselves run in memory, and the program's files are stored in the camera's `/tmp`. Without the optional auto-start, taking the battery out for ~10 seconds brings back stock behavior. Auto-start (`--install-persist`) also changes boot settings in `/setting` and has its own uninstall step. This is unofficial software: use it at your own risk.

<p align="center">
  <img src="docs/images/rx100m2_film_picker.jpg" alt="Custom BIONZ LOOKS scrollable Film Picker Menu with 3D LUT badges and Strength bar running live on Sony RX100 II LCD" width="720" />
</p>

---

## Features

### 1. Custom On-Screen HUD, Scrollable Film Picker & Live Strength Control (`rx100_isp_test hud`)
Operated entirely with one hand in Live View — **without touching Sony's menus or flashing firmware**:
- **Short-tap `?` (Trash button):** Instant **Quick Shift** to the next film look + crisp top-center HUD pill badge (shows `"CLASSIC CHROME"` or `"CLASSIC CHROME 70%"`).
- **Hold `?` (~0.4s):** Rescans `/mnt/LOOKS` on your SD card and opens the translucent **BIONZ LOOKS** scrollable Film Picker Menu (up to **48 looks**):
  - **5-way Up / Down** or **Rear Control Wheel:** Instant `<1 ms` cursor glide + hold auto-repeat with `176 ms` apply debounce.
  - **5-way Left / Right** or **Front Lens Control Ring** (only while the menu is open)**:** Dial **Look Strength (`10% – 100%`)** live — smoothly blends Gamma, 3×3 Color Matrix, and 405-point 3D LUT deltas against Stock Sony with a live orange strength bar!
  - **Center (OK):** Confirm look & strength and close menu.
  - **`?` / `MENU` / `Fn` / Half-shutter (`S1`):** Close menu cleanly.
- **Dynamic SD Card Look Loader (`/mnt/LOOKS/`):** Drop any custom `.cube`-compiled `.blook` files into `/LOOKS/` on your SD card — they automatically appear in the picker with a cyan `SD` badge (plus `3D` badge for 3D LUT looks) the next time you hold `?`!
- **Smart Context Awareness:** Automatically disarms in Sony's `MENU`, `Playback` (so Trash deletes photos normally in Gallery), and `USB` screens.
- **Flicker-Free 60 Hz OSD Overlay:** Renders into off-screen RGBA4444 shadow buffers and runs dense 8×8 band-healing sync across both `/dev/stream` OSD planes so blinking Sony Live View icons never punch holes through the menu.
- **SRAM Self-Healing:** Automatically re-applies your active look & strength after wake from sleep or returning from Playback.

### 2. Live Creative Style Menu Watcher (`rx100_isp_test watch`)
Alternative mode that polls Sony's built-in Creative Style setting (`0x01070175`) via `/usr/bin/bk.elf` and maps each built-in style (`Vivid`, `Portrait`, `Landscape`, `Sunset`, `B&W`) to a custom `.blook` preset (`Standard` restores stock Sony).

### 3. 21 Calibrated Film, Cinema & Street Camera Presets
All 18 color looks + 3 B&W looks combine a calibrated 9-segment Gamma curve and a 3×3 Q10 Color Matrix (pre-composed against the RX100 II's live stock Standard matrix `[1252, -257, 29; -98, 1227, -105; 37, -256, 1244]`), verified by an automated perceptual separation test (mean ΔE76 ≥ 5.2, median 16.6 across all 153 color pairs) so every shot—from Shot #1 to Shot #1,000—matches Live View identically without hardware 3D LUT capture-latch dropouts:

| Menu # | Preset File | Look Name | Character |
| :---: | :--- | :--- | :--- |
| 0 | *(stock)* | **STOCK SONY** | Factory RX100 II color & tone curve |
| 1 | `slot_08.blook` | **CLASSIC CHROME** | Muted cyan-blues, deep shadows, warm matte highlights |
| 2 | `slot_09.blook` | **CLASSIC CUBAN NEG** | Warm amber-gold highlights, rich red-rust shadows, punchy contrast |
| 3 | `slot_07.blook` | **KODAK PORTRA 400** | Warm golden skin tones, pastel greens, gentle highlight roll-off |
| 4 | `slot_06.blook` | **KODAK GOLD 200** | Sunny nostalgic warmth, golden yellows, vintage consumer-film curve |
| 5 | `slot_02.blook` | **FUJI VELVIA 50** | Vivid slide-film saturation, deep emerald greens & cobalt skies |
| 6 | `slot_04.blook` | **FUJI PRO 400H** | Airy pastel-cyan highlights, soft low-contrast wedding-film palette |
| 7 | `slot_05.blook` | **CINESTILL 800T** | Tungsten cool-teal shadows with warm amber highlights |
| 8 | `slot_10.blook` | **FUJI ETERNA** | Low-contrast, desaturated cinema-flat look for grading / moody scenes |
| 9 | `slot_11.blook` | **KODACHROME 64** | Classic archival reds, crisp micro-contrast, deep blacks |
| 10 | `slot_03.blook` | **FUJI PROVIA 100F** | Balanced natural slide film with crisp neutral tone curve |
| 11 | `slot_12.blook` | **FUJI ACROS 100 BW** | High-contrast monochrome with deep blacks and crisp midtones |
| 12 | `slot_13.blook` | **ILFORD HP5 WARM** | Classic warm-toned silver-gelatin B&W with open shadows |
| 13+ | `01_ricoh_gr_positive.blook` | **RICOH GR POSITIVE** | Iconic pocket street look: punchy micro-contrast, deep blacks & cobalt skies |
| 13+ | `02_leica_classic.blook` | **LEICA CLASSIC** | Refined natural contrast, rich shadows, restrained olive greens, true skin |
| 13+ | `03_vision3_250d.blook` | **KODAK VISION3 250D** | 35mm cinema daylight stock: buttery highlight roll-off, cool-emerald shadows |
| 13+ | `04_vision3_500t.blook` | **KODAK VISION3 500T** | Night/cafe cinema tungsten: moody slate shadows & glowing warm lamps |
| 13+ | `05_cinestill_50d.blook` | **CINESTILL 50D** | Bright-sun / beach daylight: crisp warmth, airy pastel skies |
| 13+ | `06_agfa_vista_400.blook` | **AGFA VISTA 400** | Nostalgic 2000s travel look: punchy reds & blues, rosy-warm midtones |
| 13+ | `07_kodak_ultramax_400.blook` | **KODAK ULTRAMAX 400** | Everyday sunny travel all-rounder: golden highlights & vivid blues |
| 13+ | `08_kodak_trix_400.blook` | **KODAK TRI-X 400 BW** | Gritty photojournalism street B&W: crushed blacks & bold highlight pop |
| 13+ | `09_polaroid_warm.blook` | **POLAROID WARM FADE** | Lifted milky shadows, vintage teal darks & warm instant-film nostalgia |

---

## Architecture

`bionz-looks` patches the CXD4132 CamCore Color Correction hardware SRAM directly in RAM (zero firmware repacking):

- **96 × `u32` Piecewise 9-Segment Gamma SRAM** (`0xF4015300`) + 9 log2 knot-count registers (`0xF4015494`)
- **3×3 Q10 Color Matrix** — Stills/Main (`0xF401550C`) & Live View (`0xF401C308`), supporting both direct calibrated matrices and `look × stock` composition
- **405-point (`5×9×9`) 8-bank Hardware 3D LUT SRAM** (`0xF4017000..0xF4017800`, `0x654` bytes, write-enable `0xF4015D40`, packed `dY[22:16] | dCb[14:8] | dCr[6:0]`)
- **Atomic 16-bit Thumb Writer Patching (`0x4770` `bx lr`)** with 32-byte writer signatures, `ORIL` header verification, pre-mapped rollback, fresh stock SRAM snapshotting, multi-CPU cache flush, and full post-write readback of every word
- **Direct OSD & VIPT-Coherent Input Engine:** Double-buffered `640×480` `RGBA4444` `/dev/stream` overlay (`0x866F0000`, `0x86786000`) + ARM11 MPCore VIPT cache-color-matched `InfraInput` per-key inhibit (`libObj.so + 0x00FBB9A0`)

Deep-dive hardware notes: [`docs/RX100M2_HW_MAP.md`](docs/RX100M2_HW_MAP.md) · [`docs/H10_SOURCE_DESIGN.md`](docs/H10_SOURCE_DESIGN.md) · [`docs/PERSISTENCE_DESIGN.md`](docs/PERSISTENCE_DESIGN.md).

---

## How to Install / Load on Your RX100 II (No Firmware Flashing)

`bionz-looks` does **not** flash or overwrite your camera's firmware (`/system` and `/usr` are never modified; `/setting` only by the optional auto-start below). Instead, it loads over USB Service Mode into live RAM via [`ma1co/Sony-PMCA-RE`](https://github.com/ma1co/Sony-PMCA-RE), stays active across normal power-off/on cycles (`warm.mode=2`), and **completely resets to factory stock if you pull the battery for ~10 seconds**.

### Prerequisites
1. **Camera:** Sony Cyber-shot **DSC-RX100 II (`DSC-RX100M2`)** running official firmware **v1.10** (check `MENU → Setup → Version`; also compatible with v1.00 CamCore offsets, though v1.10 is recommended — official Sony updater can be fetched/verified with `python3 tools/fetch_firmware.py`).
2. **Computer (macOS / Linux / Windows):**
   - **Python 3.8+**
   - **[Zig](https://ziglang.org/)** (zero-setup ARMv6 SoftVFP cross-compiler — `brew install zig` on macOS)
   - **`libusb`** (`brew install libusb` on macOS, `sudo apt install libusb-1.0-0` on Ubuntu/Debian)
   - A good **data-capable micro-USB cable** plugged directly into your computer (avoid unpowered hubs if USB handshake fails).

### Step 1 — Clone `bionz-looks` & `Sony-PMCA-RE`
```bash
git clone https://github.com/geongeorge/bionz-looks.git
git clone https://github.com/ma1co/Sony-PMCA-RE.git

# Set up Python venv for Sony-PMCA-RE USB access
python3 -m venv .pmca-venv
.pmca-venv/bin/pip install -r Sony-PMCA-RE/requirements.txt pyusb
```

### Step 2 — Build the ARMv6 Binary & 21 Film Presets
```bash
cd bionz-looks
make          # Cross-compiles ARMv6 binaries, verifies ELF constraints, builds 21 film looks
make test     # Runs offline compiler, ΔE separation, color-math & optional Unicorn emulation tests
```

### Step 3 — Prepare Your RX100 II
On the camera:
1. Go to **`MENU → Setup (Toolbox) → USB Connection`** and set it to **`Mass Storage`**.
2. Set your **Mode Dial** to **`P`**, **`A`**, **`S`**, or **`M`** *(avoid `Superior Auto / iAuto+`, which uses multi-frame indoor stacking)*.
3. Set **`Creative Style`** to **`Standard`** (neutral baseline for all film looks).
4. Power the camera **ON** and plug the micro-USB cable into your computer (wait until `"USB Mode / Mass Storage"` appears on the LCD).

### Step 4 — Deploy to the Camera (One Command)
From inside `bionz-looks/`:
```bash
sudo ../.pmca-venv/bin/python tools/deploy_hud.py --pmca-dir ../Sony-PMCA-RE
```
What this does (~10–20 seconds):
1. Cleanly unmounts Sony USB volumes on macOS and opens a temporary USB Service Mode shell via `Sony-PMCA-RE` (never touches firmware flash).
2. Verifies `av-cam.bin`'s `ORIL` magic and all four 32-byte ISP writer signatures before touching anything.
3. Uploads `build/rx100_isp_test` and all 21 calibrated `.blook` presets to `/tmp/LOOKS` and calls `sync`.
4. Launches the **Custom On-Screen HUD & Film Picker** daemon (`rx100_isp_test hud`) and cleanly unmounts the SD card.

When you see **`Done! Sony SD volumes cleanly unmounted — safe to unplug USB and shoot.`**, unplug the USB cable:
- **Short-tap `?`** → instant **Quick Shift** to the next film look + top HUD pill.
- **Hold `?` (~0.4s)** → opens the **BIONZ LOOKS** scrollable Film Picker Menu (`Up/Down` or Rear Wheel = scroll look, `Left/Right` or Front Lens Ring = Strength `10%–100%`, `OK` = confirm, `?` = close).

### Re-Launching After a Battery Swap (~3 Seconds)
Normal power-off keeps `bionz-looks` running in RAM (`warm.mode=2`). If you pull the battery to swap cells, your `/tmp/LOOKS` presets stay stored on `/dev/nflasha7`, so you can restart in ~3 seconds with:
```bash
sudo ../.pmca-venv/bin/python tools/deploy_hud.py --pmca-dir ../Sony-PMCA-RE --skip-looks
```

### Adding Unlimited Custom `.cube` Film Looks via SD Card
Compile any `.cube` 3D LUT into a 2,144-byte `.blook` file and copy it into a **`LOOKS/`** folder at the root of your SD card:
```bash
python3 tools/cube_to_blook.py cube my_portra.cube -o /Volumes/YOUR_SD/LOOKS/my_portra.blook --name "MY PORTRA"
```
Every time you **hold `?`** on the camera, `bionz-looks` automatically scans `/mnt/LOOKS` on your SD card and adds your custom looks with a cyan `SD` badge (up to 48 looks total).

### Optional: Permanent Cold-Boot Persistence (Survives Power-Off, Battery Pull & SD Swap)
By default, `deploy_hud.py` runs 100% in RAM (pulling the battery resets to stock). If you want `bionz-looks` to **auto-start automatically on every boot** and remember your last selected look & strength:
```bash
sudo ../.pmca-venv/bin/python tools/deploy_hud.py --pmca-dir ../Sony-PMCA-RE --install-persist
```
How it works safely (no `LD_PRELOAD`, USB recovery `sen.elf` stays untouched):
- Switches `/setting/kemco.txt` from `warm.mode=2` → `warm.mode=0` and runs Sony's official `wbi_drop` (first backing up stock `kemco.txt` and `/dev/nflasha5` header to `../dumps/setting_backup/`).
- Installs a tiny 1.4 KB static ARMv6 wrapper at `/tmp/bionz_bin/im.elf` via `/setting/env.txt` `PATH` (`dmode = 3`) that spawns `/tmp/rx100_isp_test hud-boot` and immediately `execve()`s stock `/usr/bin/im.elf`.
- **Physical SD-card kill switch:** Create an empty file `LOOKS/DISABLE` (or `BIONZ_DISABLE` at SD root) to boot 100% stock without a computer.
- **One-command full uninstall (restores factory stock + fast WBI boot):**
  ```bash
  sudo ../.pmca-venv/bin/python tools/deploy_hud.py --pmca-dir ../Sony-PMCA-RE --uninstall-persist
  ```

### Updating a camera that already has persistence
`tools/safe_update.py` replaces only the look program. It backs up first, stops the running look program over USB, verifies the new file, and can roll back.

```bash
shasum -a 256 build/rx100_isp_test   # digest of the build you tested
sudo ../.pmca-venv/bin/python tools/safe_update.py update --sha256 <digest> \
  --pmca-dir ../Sony-PMCA-RE --backup-dir ../camera-backup
```

Then restart once: battery out for 10 seconds. The power switch only suspends the camera.

Use a new backup folder for each update. Run it with `--help` for the slower one-step-at-a-time way, `check`, `disable`, `rollback` and what to do if the connection drops.

### Sleep and wake
The camera resets its image processor when it sleeps, and Sony's code programs it again only at the first shot. The HUD notices this, releases Sony's code, and puts the look back within seconds. **If the look's name is not on screen, the look is not active yet.**

### Other Modes & Uninstalling / Resetting to Factory Stock
- **Use built-in Creative Style menu instead of HUD:**
  ```bash
  sudo ../.pmca-venv/bin/python tools/deploy_hud.py --pmca-dir ../Sony-PMCA-RE --mode watch
  ```
- **Stop daemon & restore stock ISP over USB:**
  ```bash
  sudo ../.pmca-venv/bin/python tools/deploy_hud.py --pmca-dir ../Sony-PMCA-RE --stop
  ```
- **Instant hardware reset (no computer needed):** Unplug USB and **pull the battery for ~10 seconds** — the camera boots 100% factory stock. With cold-boot persistence installed, looks start again on the next boot: put an empty file named `DISABLE` in the SD card's `LOOKS` folder first.

---

## Offline Tools

### Compile Your Own `.cube` 3D LUT
```bash
python3 tools/cube_to_blook.py cube my_fuji_lut.cube -o build/LOOKS/slot_08.blook --name "My Look"
```

### Preview a Compiled `.blook` Offline
```bash
python3 tools/preview_blook.py build/LOOKS/slot_08.blook -o classic_chrome_preview.png
```

### Fetch Official Sony v1.10 Firmware (Clean-Room)
Proprietary Sony firmware binaries are never committed to this repo. To download, SHA-256 verify, and carve `FirmwareData.dat` directly from Sony's official CDN:
```bash
python3 tools/fetch_firmware.py -o firmware_v110
```

`tests/test_unicorn_isp.py` automatically runs the real ARMv6 `rx100_isp_test` binary inside Unicorn against your unpacked v1.10 `av-cam.bin` (`RX100M2_AVCAM_BIN=/path/to/av-cam.bin` if not in `../unpacked`), skipping cleanly otherwise.

---

## Camera CLI (`rx100_isp_test`)

| Subcommand | Description |
| :--- | :--- |
| `hud [avcam_pa]` | Launch Custom On-Screen HUD & Film Picker daemon (`/tmp/bionz_hud.log`) |
| `hud-boot [avcam_pa]` | Cold-boot HUD mode (waits up to 30s for `im.elf`/OSD/DDR, restores last confirmed look) |
| `watch [avcam_pa]` | Launch built-in Creative Style menu watcher daemon (`/tmp/bionz_watch.log`) |
| `stop [avcam_pa]` | Stop running daemon, release all key inhibits, clear OSD, and restore stock ISP |
| `probe-ddr [avcam_pa]` | Read-only check of `av-cam.bin` `ORIL` header + 4 × 32-byte writer signatures |
| `probe-mmio [avcam_pa]` | Read-only live ISP register probe & stock snapshot capture |
| `apply <file.blook>` | Apply a single `.blook` v2 file directly to ISP SRAM with readback verification |
| `restore [avcam_pa]` | Un-patch all writers and restore stock ISP SRAM snapshot |
| `run-detached <blook> <delay_s> <dur_s>` | Timed test apply + auto-restore after unplugging USB |

Exit codes: `0` ok, `1` usage/environment, `2` DDR or `.blook` verification failed, `3` apply/restore refused, `4` applied but readback differed, `5` stock snapshot rejected.

---

## Repository Layout

```text
bionz-looks/
├── docs/
│   ├── SUPPORTED_CAMERAS.md        # Which Sony cameras work, and what was checked
│   ├── TEST_YOUR_CAMERA.md         # Read-only check for other cameras, with a Claude prompt
│   ├── RX100M2_HW_MAP.md           # Verified CXD4132 v1.10 ISP, OSD & InfraInput hardware map
│   ├── H10_SOURCE_DESIGN.md        # Alternate color paths & DDR source-table parser
│   └── PERSISTENCE_DESIGN.md       # Why persistent flash hooks are intentionally omitted
├── include/
│   ├── blook_format.h              # Shared 2,144-byte `.blook` v2 format + range/CRC32 validation
│   └── cxd4132_isp.h               # RX100 II v1.10 MMIO addresses & 32-byte writer signatures
├── src/
│   ├── linux_eabi_sys.h            # Zero-libc ARM Linux 2.6.29 raw syscalls + ARMv6 barriers
│   ├── isp_engine.h                # Fail-closed RAM-only ISP verify/snapshot/apply/restore
│   ├── osd_hud.h                   # Zero-flicker 640×480 RGBA4444 shadow-buffer HUD & 60 Hz band-heal
│   ├── rx100_input.h               # VIPT-cache-coherent InfraInput button reader & per-key inhibitor
│   ├── rx100_isp_test.c            # Standalone static ARMv6 CLI, HUD picker & Creative Style watcher
│   ├── bionz_im_launcher.c         # Tiny 1.4 KB static ARMv6 im.elf cold-boot wrapper (SD kill switch)
│   ├── bionz_looks.c               # Experimental 2-segment LD_PRELOAD `.so` (do not stage persistently)
│   ├── sonyld_2seg.ld              # 2-PT_LOAD linker script required by Sony's /lib/libsonyld.so
│   └── libsonydl_stub.c            # Link-time stub for DT_NEEDED libsonydl.so
├── tools/
│   ├── check_camera.py             # Read-only: which camera is this, and can it work?
│   ├── scan_firmware.py            # Look for the needed functions in unpacked Sony firmware
│   ├── deploy_hud.py               # One-command USB Service Mode deployer (HUD / watcher / stop)
│   ├── bringup.py                  # Low-level USB Service Mode probe, RAM dumper & H10 analyzer
│   ├── cube_to_blook.py            # Pure-Python `.cube` 3D LUT & recipe -> `.blook` v2 compiler
│   ├── preview_blook.py            # Pure-Python `.blook` v2 decoder & PNG/PPM previewer
│   ├── fetch_firmware.py           # Official Sony CDN v1.10 downloader, SHA-256 verifier & UFU carver
│   ├── check_elf.py                # Build-time ELF verifier (2 PT_LOAD, DT_HASH, lazy bind, SoftVFP)
│   └── data/rx100m2_scatter.json   # 405-entry 8-bank hardware 3D LUT scatter map
├── presets/recipes.json            # 21 calibrated film simulation looks + 4 hardware test presets
└── tests/
    ├── test_cube_to_blook.py       # Compiler, companding & color-math tests
    ├── test_preview_blook.py       # `.blook` decoder & preview renderer tests
    ├── test_heal.py                # Reset / sleep recovery against Sony's real writers (Unicorn)
    ├── test_safe_update.py         # Updater, with USB lost at every operation
    ├── test_bringup.py             # Mocked USB senser bring-up & H10 dump analyzer tests
    └── test_unicorn_isp.py         # Runs real ARMv6 binary against v1.10 av-cam.bin in Unicorn
```

---

## Credits & Prior Art

- [`ma1co/Sony-PMCA-RE`](https://github.com/ma1co/Sony-PMCA-RE) & [`ma1co/fwtool.py`](https://github.com/ma1co/fwtool.py) — USB updater/service shell and FDAT firmware tooling.
- [`AlphaPrism-dev/prism-research`](https://github.com/AlphaPrism-dev/prism-research) (formerly `ivica00/bionz-x-research`) — BIONZ X ISP reverse engineering and runtime film-simulation methodology.
- [`voxivoid/recipe-lab-sony-pmca`](https://github.com/voxivoid/recipe-lab-sony-pmca) & [`voxivoid/a6000-qemu`](https://github.com/voxivoid/a6000-qemu) — A6000 CamCore CC gamma/matrix RAM-patching reference.

## License

MIT — clean-room research & code only; no Sony proprietary firmware files are included.
