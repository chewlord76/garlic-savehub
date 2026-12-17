# Garlic SaveHub

> **The First 100% Standalone On-Console PS5 Save Downloader, Brand-New Slot Creator & PC-to-PS5 Save Converter** — running natively on a jailbroken PS5 (**FW 13.60 Relapse**) with **zero PC, phone, or background companion server**.

[![Platform](https://img.shields.io/badge/Platform-PS5%20(FW%2013.60%20Relapse)-6f42c1.svg)](#architecture--how-ps5-saves-work-on-fw-1360)
[![TLS](https://img.shields.io/badge/TLS-Statically%20Linked%20BearSSL%200.6-0ea5e9.svg)](#why-bearssl-06-zero-kernel-panics)
[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)

---

## Why Garlic SaveHub Exists

Traditional console save tools expect you to run a helper app on a PC or phone, manually transfer ZIPs back and forth, dump encrypted images, unpack archives, guess container formats, resign `param.sfo`, rebuild PFS containers, and overwrite your own hard-earned progress slot just to test a downloaded save.

**Garlic SaveHub brings the entire pipeline natively onto the PS5 itself.** Launch it on your console and everything runs locally on `127.0.0.1:8085`, automatically popping open the PS5's built-in WebKit browser right on your TV so you can browse, download, convert, and install saves using only your DualSense controller.

Even better: Garlic SaveHub doesn't force you to overwrite your personal saves — its **Brand-New Slot** engine creates completely separate, clean, signed PS5 save slots alongside your existing saves while keeping your originals untouched.

---

## Exclusive Capabilities

### 1. Create Brand-New PS5 Save Slots (Zero Overwrite)
Instead of sacrificing an existing save slot:
- Select **Brand-New Slot (Recommended)** and pick any existing save slot of that game solely as a **read-only donor template** (never modified).
- Garlic SaveHub extracts the donor's signed `sce_sys/keystone`, `PARAMS` HMAC, `TITLE_ID`, and PFS filesystem geometry.
- Formats/clones a dedicated save image using native FW 13.60 CoW + `sceFsUfsAllocateSaveData(..., 0x80)` allocation, injects the new payload, patches `SAVEDATA_DIRECTORY`, `SUBTITLE`, `DETAIL`, and `ACCOUNT_ID`, finalizes `PS5PARAM` metadata via `/dev/pfsctldev`, copies `icon0.png`, and registers the new slot directly into `savedata.db`.
- Automatic non-colliding slot numbering (e.g., if `SAVEDATASARC0001..0003` already exist, it installs safely to `SAVEDATASARC0000` or `SAVEDATASARC0004`) with an atomic non-overwrite guard.

### 2. Built-In TLS Client Powered by BearSSL 0.6 (Zero Kernel Panics)
Inside jailbroken PS5 payloads on FW 13.60, calling Sony's `libSceHttp2.sprx` / `libSceSsl.sprx` triggered fatal kernel traps (`Fatal trap 12`).
- Garlic SaveHub rips out `libSceHttp2` / `libSceSsl` completely and statically compiles **BearSSL 0.6** (`third_party/bearssl`) over raw POSIX BSD TCP sockets.
- Full HTTPS client (`src/http_fetch.c`) with redirect tracking, `chunked` / `Content-Length` decoding, and domain-scoped session cookies (`/data/savehub/garlic_cookie.txt`).
- Fetches metadata and multi-megabyte save bundles straight onto the PS5 cleanly with **0 panics**.

### 3. Multi-Format Community Save Unpacker (GarlicSaves SaveDB + Apollo + URLs + USB)
- **67,000+ Title Database + Local Game Detection:** Searches `garlicsaves.com` directly from the PS5 and lists every game installed on your console via `/system_data/priv/mms/app.db`.
- **GarlicSaves SaveDB (`garlicsaves.com/savedb`):** Sign in on-console, browse community PS5 & PS4 saves, and 1-click download & install.
- **Smart Container Unwrapping (`src/savehub_ext.c`):** Automatically inspects ZIP bundles in RAM, traverses `<sha256>/dec/` multi-bundle structures, detects donor formats (e.g. `ASAV` vs `JSAV`), unwraps `SLAYER1\0`-encapsulated binaries (such as `dec/chives.dat` → raw `ASAV`), and dynamically maps slot payload names (`SARC0000` → `SARC0004`).
- **Apollo Save Database (`bucanero/apollo-saves`):** Browse and install thousands of PS4 (`CUSA`) saves from GitHub into PS4 backward-compat slots on your PS5.
- **Direct ZIP URL & exFAT USB Importer:** Fetch any `.zip` save from the web or browse `/mnt/usb0` .. `/mnt/usb7`.

### 4. On-Console PC → PS5 Save Conversion Lab (`src/pc_convert.c`)
Experiment with PC saves (Steam / Epic / Nexus Mods) directly from an exFAT USB drive on your TV:
- Inspect target PS5 slot files & raw hex/ASCII headers (`GVAS`, `BND4`, `PSIN`, `RSAV`, `ASAV`, zlib, etc.).
- Built-in transform pipeline:
  - **Raw Direct Swap** (shared-engine Unreal `.sav`, RE Engine, Unity)
  - **GTA V (`PC → PS4/PS5`)** (`PSIN` header realignment `0x108 → 0x114`)
  - **RDR 2 (`PC → PS4/PS5`)** (`RSAV` header realignment `0x110 → 0x120`)
  - **Donor Header Transplant** (copy first `N` bytes from your native PS5 save header)
  - **Custom Byte Strip / Prepend + Exact Donor Size Pad/Trim**

### 5. Automatic Pre-Overwrite Snapshots & Atomic Rollback
Even if you intentionally choose **Overwrite Existing Slot** or experiment in the PC Save Lab:
- Garlic SaveHub saves a pre-flight backup snapshot (`sdimg_*` + `.bin` sealed key if PS4) to `/data/savehub/backups/`.
- Restoring any snapshot verifies integrity and performs an atomic `.tmp` → `rename()` rollback with 1 click.

---

## Architecture & How PS5 Saves Work on FW 13.60

| Component | Details |
| :--- | :--- |
| **PS5 Save Images** | `/user/home/<uid_hex>/savedata_prospero/<PPSAxxxxx>/sdimg_<dir>` (encrypted PFS CoW image, 96-byte `pfsSKKey` at `0x800`, `PS5PARAM` metadata blob at `0xC00`) |
| **PS4 Compat Saves** | `/user/home/<uid_hex>/savedata/<CUSAxxxxx>/sdimg_<dir>` + `<dir>.bin` companion key |
| **Save Metadata DB** | `/system_data/savedata_prospero/<uid_hex>/db/user/savedata.db` + `savedata_prospero_meta/user/<tid>/<dir>_icon0.png` |
| **Native Mounting** | `/dev/pfsmgr` (`0xc0845302`) key recovery → `sceFsMountSaveData` → `/dev/pfsctldev` `PS5PARAM` finalization (`ps5param.c`, `pfs_rebuild.c`) |
| **SFO Editing** | Custom in-place UTF-8 & ownership resigner (`src/sfo_account.h`) verified by host unit tests (`tests/test_sfo_patch.c`) |
| **Web Server & UI** | Multi-threaded native HTTP server on port `8085` serving embedded single-page WebUI (`src/ui.html` → `src/ui.h`) |

---

## Quick Start on Your PS5

Download the latest release assets from the [**Releases**](../../releases) page (or build from source below):

### Option 1: exFAT USB / Homebrew Launcher (`websrv` / Itemzflow)
Copy the `GarlicSaveHub` bundle onto your exFAT USB drive (or `/data/homebrew/GarlicSaveHub/` via FTP):
```text
<USB>:\homebrew\GarlicSaveHub\
  ├── eboot.elf
  ├── homebrew.js
  ├── param.json
  └── sce_sys\icon0.png
```
Or run on Windows:
```powershell
.\deploy_to_ps5.ps1 -UsbDrive E:
```
Launch **Garlic SaveHub** from the Homebrew Launcher — **no PC needed once copied**.

### Option 2: Send ELF Directly via `elfldr` (Port 9021)
```powershell
.\deploy_to_ps5.ps1 -Ps5Ip <YOUR_PS5_IP>
```
Pass `--no-browser` if you only want the HTTP UI listening at `http://<YOUR_PS5_IP>:8085` without opening the PS5 WebKit browser.

---

## Building from Source & Running Tests

Requirements:
- WSL (Ubuntu) with [`ps5-payload-sdk`](https://github.com/ps5-payload-dev/sdk) installed at `/opt/ps5-payload-sdk`
- `clang`, `make`, `xxd`

Build both `garlic-savehub.elf` and `dist/homebrew/GarlicSaveHub/eboot.elf`:
```powershell
.\build_ps5.ps1
```

Run host unit & TLS integration tests (in WSL):
```bash
clang -O2 -Wall -Wextra -Werror src/pc_convert.c tests/test_pc_convert.c -o /tmp/test_pc_convert && /tmp/test_pc_convert
clang -O2 -Wall -Wextra -Werror -Wno-unused-function tests/test_sfo_patch.c -o /tmp/test_sfo_patch && /tmp/test_sfo_patch
```

---

## Credits & Acknowledgments

- **[earthonion/garlic-savemgr](https://github.com/earthonion/garlic-savemgr)** (`@earthonion`, `@c0w-ar`, `@hzhreal`, `@Team-Alua`) — foundational PS5 PFS/CoW/PS5PARAM/SQLite save manager architecture (`src/main.c`, `src/CMP/*`, `src/sfo_account.h`).
- **[BearSSL 0.6](https://bearssl.org/)** — compact, constant-time TLS 1.2 library that runs cleanly inside sandboxed PS5 payloads without touching Sony's SSL/HTTP2 SPRXs.
- **[ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk)** — open-source PS5 ELF toolchain & payload SDK.
- **[GarlicSaves](https://garlicsaves.com/)** & **[Apollo Save DB](https://github.com/bucanero/apollo-saves)** — community save ecosystems.

Licensed under the **GNU General Public License v3.0** — see [LICENSE](LICENSE) for full terms.
