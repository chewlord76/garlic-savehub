# Garlic SaveHub

**Download & install PS5 and PS4 game saves directly on your jailbroken PS5 — right from your TV, with zero PC, phone, or background app required.**

No FTP servers. No USB swapping every time you want a save. No resigning tools on Windows. And **zero risk of losing your own saves** — Garlic SaveHub installs downloads into a **brand-new save slot** right next to your existing ones.

[![Platform](https://img.shields.io/badge/Platform-PS5%20(FW%2013.60%20Relapse)-6f42c1.svg)](#under-the-hood-technical-details)
[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)
[![Release](https://img.shields.io/badge/Download-v1.0.0-16a34a.svg)](../../releases/tag/v1.0.0)

---

## Why People Use This Instead of the Old PC Hassle

1. **Open Garlic SaveHub on your PS5** — the UI opens right in your PS5 browser on your TV (controller-friendly).
2. **Search any game** — automatically detects games installed on your PS5 or searches **67,000+ PS5 & PS4 titles**.
3. **Click Download & Install** — downloads directly on your PS5 from **GarlicSaves SaveDB**, **Apollo PS4 SaveDB**, or any direct `.zip` link.
4. **Play immediately** — creates a **brand-new, signed save slot** alongside your personal saves without touching your own progress.

> **100% On-Console:** Once you copy the homebrew app onto your PS5 or USB once, **you never need a PC or phone running again.**

---

## Everything Included in One App

- **1-Click Community Save Downloader:** Sign into **GarlicSaves SaveDB** directly on your PS5, browse **Apollo Save DB** (thousands of PS4 saves), paste any save `.zip` URL, or import `.zip`s from an exFAT USB stick.
- **Brand-New Slot Creation (Zero Overwrite):** Automatically creates a clean extra save slot (with its own title, description, and icon) using any existing save slot only as a read-only template. Your original saves stay completely untouched.
- **Auto-Backup Snapshots & 1-Click Rollback:** If you ever choose to overwrite a slot or experiment with files, SaveHub snapshots your original save first so you can undo in one click.
- **PC → PS5 Save Lab (Optional):** Want to try a Steam/Epic PC save from Nexus Mods? Plug in an exFAT USB stick and convert/test it right from your TV (supports direct swaps, header shifts for GTA V / RDR 2, donor header transplanting, and pad/trim).

---

## Quick Start (2 Minutes, One-Time Setup)

Grab the files from [**Releases v1.0.0**](../../releases/tag/v1.0.0):

### Option A: Homebrew Launcher / exFAT USB (`websrv` / Itemzflow)
Copy the `GarlicSaveHub` folder from `GarlicSaveHub-homebrew-v1.0.0.zip` to `<USB>:\homebrew\GarlicSaveHub\` (or `/data/homebrew/GarlicSaveHub/`):
```text
<USB>:\homebrew\GarlicSaveHub\
  ├── eboot.elf
  ├── homebrew.js
  ├── param.json
  └── sce_sys\icon0.png
```
Or from Windows:
```powershell
.\deploy_to_ps5.ps1 -UsbDrive E:
```
Launch **Garlic SaveHub** from Homebrew Launcher on your PS5 and control everything on your TV.

### Option B: Send via `elfldr` (Port 9021)
```powershell
.\deploy_to_ps5.ps1 -Ps5Ip <YOUR_PS5_IP>
```
Pass `--no-browser` if you want to control it from another browser at `http://<YOUR_PS5_IP>:8085` without auto-opening WebKit on the PS5.

---

## Under the Hood (Technical Details)

For developers and modders curious how all of this works natively on **FW 13.60 Relapse** without an external companion PC:

### Statically Linked BearSSL 0.6 Over Raw TCP (Zero Kernel Panics)
Inside jailbroken ELF payloads on FW 13.60, Sony's `libSceHttp2.sprx` and `libSceSsl.sprx` trigger fatal kernel traps (`Fatal trap 12`). Garlic SaveHub removes both SPRXs completely and compiles **BearSSL 0.6** (`third_party/bearssl`) directly into the payload over POSIX BSD sockets.
- Custom HTTP/1.1 client (`src/http_fetch.c`) handles redirects, chunked & `Content-Length` transfers, and domain-scoped cookies (`/data/savehub/garlic_cookie.txt`).
- Fetches multi-megabyte archives over HTTPS straight onto the PS5 with **0 panics**.

### Zero-Overwrite Brand-New Slot Architecture (`savehub_create_new_slot_and_install`)
1. Mounts the selected local save strictly on a scratch copy (`/data/save_files/`) to read its signed `sce_sys/keystone`, `PARAMS` HMAC, `TITLE_ID`, `ASAV` signature, and PFS CoW geometry.
2. Allocates/prepares a separate encrypted PPR image via `sceFsUfsAllocateSaveData(..., 0x80)` + FW 13.60 CoW (`0x80109115`) / CoW donor-clone fallback.
3. Inspects incoming archives in RAM (`miniz`), traverses GarlicSaves `<sha256>/dec/` multi-bundle structures, unwraps `SLAYER1\0`-encapsulated payloads (e.g., `dec/chives.dat` → raw `ASAV`), and remaps slot filenames (`SARC0000` → `SARC0004`, etc.).
4. Patches `SAVEDATA_DIRECTORY`, `SUBTITLE`, `DETAIL`, and `ACCOUNT_ID` in `param.sfo` (`src/sfo_account.h`), updates `icon0.png`, unmounts, finalizes `PS5PARAM` metadata via `/dev/pfsctldev`, performs an atomic existence-checked write (`sdimg_<new_dir>`), and inserts full slot metadata into `/system_data/savedata_prospero/<uid>/db/user/savedata.db`.

| Subsystem | Implementation |
| :--- | :--- |
| **Native Save Paths** | PS5: `/user/home/<uid>/savedata_prospero/<PPSAxxxxx>/sdimg_<dir>` · PS4: `/user/home/<uid>/savedata/<CUSAxxxxx>/sdimg_<dir>` + `.bin` |
| **Key & Metadata Layer** | `/dev/pfsmgr` (`0xc0845302`) sealed key recovery · `sceFsMountSaveData` · `/dev/pfsctldev` `PS5PARAM` (`src/CMP/ps5param.c`, `src/CMP/pfs_rebuild.c`) |
| **Embedded Web Server** | Multi-threaded C server on port `8085` serving compiled-in UI (`src/ui.html` → `src/ui.h`) |
| **Local Game Indexing** | Reads installed titles from `/system_data/priv/mms/app.db` via SQLite3 |

### Building from Source & Host Tests

Requires WSL (Ubuntu) with [`ps5-payload-sdk`](https://github.com/ps5-payload-dev/sdk) at `/opt/ps5-payload-sdk`, `clang`, `make`, and `xxd`:
```powershell
.\build_ps5.ps1
```
Run host unit tests in WSL:
```bash
clang -O2 -Wall -Wextra -Werror src/pc_convert.c tests/test_pc_convert.c -o /tmp/test_pc_convert && /tmp/test_pc_convert
clang -O2 -Wall -Wextra -Werror -Wno-unused-function tests/test_sfo_patch.c -o /tmp/test_sfo_patch && /tmp/test_sfo_patch
```

---

## Credits & License

- Built on PS5 PFS / CoW / `PS5PARAM` / SQLite foundations from **[earthonion/garlic-savemgr](https://github.com/earthonion/garlic-savemgr)** (`@earthonion`, `@c0w-ar`, `@hzhreal`, `@Team-Alua`).
- Powered by **[ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk)**, **[BearSSL 0.6](https://bearssl.org/)**, **[GarlicSaves](https://garlicsaves.com/)**, and **[Apollo Save DB](https://github.com/bucanero/apollo-saves)**.
- Licensed under **GNU General Public License v3.0** — see [LICENSE](LICENSE).
