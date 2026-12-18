# Garlic SaveHub

**Download, unpack, test, and install PS5, PS4, and PC game saves directly on your jailbroken PS5 — right from your TV with a DualSense controller, zero PC or USB stick required.**

No FTP servers. No manual archive extraction. No external Android/PC companion servers. **Zero risk of losing your progress** — Garlic SaveHub builds a **brand-new signed save slot** alongside your own saves, and automatically backs up anything before you ever overwrite or delete a slot.

[![Platform](https://img.shields.io/badge/Platform-PS5%20(FW%2013.60%20Relapse)-6f42c1.svg)](#under-the-hood-technical-details)
[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)
[![Release](https://img.shields.io/badge/Download-v2.0.0-16a34a.svg)](https://github.com/chewlord76/garlic-savehub/releases/latest)

---

## What's New in v2.0.0

- **Automatic Media Tab Home Screen Shortcut (`GSHB00001`):** Load `garlic-savehub.elf` once from Payload Manager / `elfldr` and it automatically registers a **Garlic SaveHub** tile right inside your PS5 **Media** tab.
- **8,000+ PC Game Save Downloader & On-Console Unpacker (Zero USB):** Search or browse saves from **SaveGame.Pro** and **SaveGameWorld**, download directly over BearSSL TLS, and unpack **`.7z`**, **`.zip`**, and **`.rar`** archives natively on your PS5 SSD.
- **One-Click PC → PS5 / PS4 Save Auto-Tester & Converter:** Pick any installed PS5 or PS4 game, and SaveHub downloads matching PC saves one by one, inspects your console's real save layout on scratch, scores compatibility, and installs the winner into a **Brand-New Slot** (with optional 1-click **Apply to Active Slot (Auto-Backup)** for single-slot games like *CONTROL Resonant*).
- **Native PS4 (`CUSA*`) + PS5 (`PPSA*`) Brand-New Slot Creation:** Creates fresh sealed-key PS4 `sdimg_*` + `.bin` slots and PS5 PPR/CoW slots identically, with full `savedata.db` registration.
- **Built-In GitHub Release Updater:** Automatically checks `chewlord76/garlic-savehub` on launch, alerts you in the UI when a newer release drops, and updates your Homebrew `eboot.elf` / stages the new ELF directly from your TV.

---

## Why People Use This Instead of the Old PC Hassle

1. **Send once from Payload Manager / `elfldr`** — Garlic SaveHub launches right on your TV **and** creates a permanent **Media tab shortcut** (`GSHB00001`) on your PS5 home screen.
2. **Download Console Saves OR Convert PC Saves** — grab verified community saves from **GarlicSaves SaveDB** & **Apollo Save DB**, **or** download Steam/PC saves and let SaveHub auto-convert them to PS5/PS4 formats right on the console.
3. **Click Install Brand-New Slot** — creates a clean extra save slot alongside your personal progress. Your own saves are treated read-only and never overwritten unless you explicitly opt in (and even then, an automatic rollback snapshot is created first).

> **100% On-Console Execution:** Every download, `.7z`/`.rar`/`.zip` extraction, header transform, AES re-encryption, and slot build runs natively on your PS5's CPU & SSD.

---

## Supported PC → PS5 / PS4 Engine Matrix

| Game / Engine Family | Detection & Conversion Behavior | Default Action |
| :--- | :--- | :--- |
| **Grand Theft Auto V Enhanced** (`SGTA5*` → `memory.dat`) | Full **BearSSL AES-256-ECB** decrypt (`PC_KEY`) → **`CHKS` / title JOAAT** recalculation → re-encrypt (`PS5_KEY`) → padded `1 MiB` `memory.dat` (also flags unsupported Legacy PC keys safely) | **Convertible (Ready)** |
| **Remedy Northlight** (*CONTROL Resonant*, etc. — `RMDB`) | Scans 100+ files, strips PC slot prefixes (`remote/slot-0_`), matches PS5 layout (`Install Brand-New Slot` or auto-backed-up `Apply to Active slot-0`) | **Convertible (Ready)** |
| **Unreal Engine 4 / 5** (`GVAS`, wrapped `GVAS`, `PBZS`, `ue4savegame.dpx.sav`) | Matches `GVAS`, scans bytes `0..280` to strip PC wrapper headers cleanly (`Strip Wrapper -> Raw UE GVAS`), skips settings/input configs | **Ready / Experimental** |
| **Red Dead Redemption 2** (`RSAV`) | Automatic `RSAV @ 0x110` → console `0x120` relocation (`+16B`) | **Convertible (Ready)** |
| **Rockstar `ASAV` / `SLAYER1\0`** (*GTA VI*, etc.) | Auto-detects `SLAYER1\0` containers (`dec/chives.dat` → raw `ASAV`) and remaps slot filenames (`SARC0000` → `SARC0004`) | **Convertible (Ready)** |
| **Larian (`LSPK` — *Baldur's Gate 3* `.lsv`) & CDPR (`CSAV` / `SAV3`)** | Direct container/magic verification (+ CDPR GOG Cross-Progression guidance) | **Convertible (Ready)** |
| **FromSoftware (`BND4` `.sl2`) & Capcom RE Engine (`DSSS`)** | Detected cleanly with clear caveats about PC Steam64 / SteamID encryption before trying | **Tryable (Experimental)** |

---

## Quick Start (Zero-Fuss Setup)

Grab the files from [**Releases v2.0.0**](https://github.com/chewlord76/garlic-savehub/releases/latest):

### Option A: Send via Payload Manager / `elfldr` (Auto-Creates Media Shortcut)
Push **`garlic-savehub.elf`** via Payload Manager or `elfldr` (port `9021`):
```powershell
.\deploy_to_ps5.ps1 -Ps5Ip <YOUR_PS5_IP>
```
On first launch, SaveHub automatically:
1. Installs the **Garlic SaveHub** tile (`GSHB00001`) into your PS5 **Media** tab.
2. Starts the on-console WebUI server on port `8085` and opens your PS5 browser.

Pass `--no-browser` if you want to control it from another browser at `http://<YOUR_PS5_IP>:8085` without auto-opening WebKit on the PS5.

### Option B: Homebrew Launcher / exFAT USB (`websrv` / Itemzflow)
Copy the `GarlicSaveHub` folder from `GarlicSaveHub-homebrew-v2.0.0.zip` to `<USB>:\homebrew\GarlicSaveHub\` (or `/data/homebrew/GarlicSaveHub/`):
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

> **Note for v1.0.0 Users:** Because `v1.0.0` shipped before the built-in GitHub release notifier existed, please replace `v1.0.0` with `v2.0.0` once via Payload Manager, USB, or PS5-Tools. From **`v2.0.0` onward**, Garlic SaveHub automatically checks GitHub for updates and prompts you right on your TV!

---

## Everything Included in One App

- **Save Library (`PPSA*` & `CUSA*`):** Search **67,000+ PlayStation titles**, auto-detect installed console games from `/system_data/priv/mms/app.db`, sign into **GarlicSaves SaveDB** directly on PS5, and browse **Apollo PS4 Save DB**.
- **PC Save Downloader & Auto-Tester:** Search **SaveGame.Pro** (direct `.7z`) & **SaveGameWorld** (`.zip`/`.rar` + multi-step form hosts), inspect magic bytes, run 1-click multi-candidate game auto-tests, and convert to PS5 or PS4 slots.
- **Settings → My PS5 Saves & Rollback:** Manage installed saves, export decrypted saves to USB, take safety snapshots, delete unused slots (auto-snapshotted first), and restore snapshots in one click.
- **Settings → Account, Diagnostics & Self-Update:** Sign into GarlicSaves, inspect `PprCreate`/`pfsmgr`/account status and trace logs, repair the Media tab shortcut, and check/download GitHub updates on-console.

---

## Under the Hood (Technical Details)

For developers and modders curious how all of this runs natively on **FW 13.60 Relapse**:

### Statically Linked BearSSL 0.6 Over Raw TCP (Zero HTTP Kernel Panics)
Inside jailbroken ELF payloads on FW 13.60, Sony's `libSceHttp2.sprx` and `libSceSsl.sprx` trigger fatal kernel traps (`Fatal trap 12`). Garlic SaveHub removes both SPRXs completely and compiles **BearSSL 0.6** (`third_party/bearssl`) directly into the payload over POSIX BSD sockets—powering HTTPS downloads, GarlicSaves login cookies, GitHub release checks, and AES-256-ECB save crypto without touching Sony's TLS stack.

### Native On-Console Multi-Archive Extraction (`src/pc_archive.c`)
Combines **LZMA SDK** (`third_party/lzma`, including PPMd/BCJ), **`dmc_unrar`** (`third_party/dmc_unrar`), and **`miniz_tinfl`** (`src/miniz_tinfl.c`) with path-traversal protection and safe single-file fallback so `.7z`, `.rar`, `.zip`, and raw `.sav` downloads unpack completely on the PS5 SSD.

### Zero-Overwrite PS5 & PS4 Slot Engine (`savehub_create_new_slot_with_writer`)
1. **PS5 (`PPSA*`):** Mounts the selected local save strictly on a scratch copy (`/data/save_files/`) to capture `sce_sys/keystone`, `PARAMS` HMAC, `TITLE_ID`, and PFS CoW geometry. Allocates a fresh PPR image via `sceFsUfsAllocateSaveData(..., 0x80)` + FW 13.60 CoW (`0x80109115`) (with CoW donor-clone fallback), patches `param.sfo` (`SAVEDATA_DIRECTORY`, `SUBTITLE`, `DETAIL`, `ACCOUNT_ID`), finalizes `PS5PARAM` metadata via `/dev/pfsctldev`, atomically moves `sdimg_<new_dir>`, copies `icon0.png`, and updates `savedata.db`.
2. **PS4 (`CUSA*`):** Generates and decrypts a fresh 96-byte PS4 sealed key via `/dev/sbl_srv` (`0x40845303`) + `/dev/pfsmgr` (`0xc0845302`), formats via `sceFsCreatePfsSaveDataImage` (with donor clone fallback), updates `param.sfo`, and writes `sdimg_<new_dir>` + `<new_dir>.bin` atomically alongside `/system_data/savedata/<uid>/db/user/savedata.db`.
3. **Media Tab Home Shortcut (`GSHB00001`):** Writes `/user/app/GSHB00001/sce_sys/param.json` (`"applicationCategoryType": 65536`, `"deeplinkUri": "http://127.0.0.1:8085/"`) + `icon0.png` and registers the tile cleanly via `libSceAppInstUtil`.

---

## Building from Source & Running Host Tests

Requires WSL (Ubuntu) with [`ps5-payload-sdk`](https://github.com/ps5-payload-dev/sdk) at `/opt/ps5-payload-sdk`, `clang`, `make`, and `xxd`:
```powershell
.\build_ps5.ps1
```
Run the full host unit + BearSSL live integration suite in WSL:
- `tests/test_pc_convert.c` — Magic classification, GTA V Enhanced AES-256-ECB + `CHKS`, RDR 2 relocation, embedded `GVAS` strip, *CONTROL Resonant* prefix mapping, `LSPK` / `DSSS` / PS4 capacity rules
- `tests/test_sfo_patch.c` — In-place SFO UTF-8 & field patching
- `tests/test_pc_archive.c` — Live `.7z`, `.zip`, `.rar`, and raw save unpacking
- `tests/test_http_fetch.c` — Live BearSSL HTTPS tests (`garlicsaves.com`, redirects, GitHub Releases API)
- `tests/test_pc_catalog.c` — Live catalog search, host resolution, async downloader, and on-console Auto-Test workflow

---

## Credits & License

- Built on PS5 PFS / CoW / `PS5PARAM` / SQLite foundations from **[earthonion/garlic-savemgr](https://github.com/earthonion/garlic-savemgr)** (`@earthonion`, `@c0w-ar`, `@hzhreal`, `@Team-Alua`).
- Media tab web-shortcut registration pattern referenced from **[itsPLK/ps5-payload-manager](https://github.com/itsPLK/ps5-payload-manager)** / **[john-tornblom](https://github.com/ps5-payload-dev)**.
- GTA V Enhanced AES-256-ECB / `CHKS` container specification referenced from **[rkzofficial/gta5-save-converter](https://github.com/rkzofficial/gta5-save-converter)**.
- Powered by **[ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk)**, **[BearSSL 0.6](https://bearssl.org/)**, **LZMA SDK**, **`dmc_unrar`**, **[GarlicSaves](https://garlicsaves.com/)**, and **[Apollo Save DB](https://github.com/bucanero/apollo-saves)**.
- Licensed under **GNU General Public License v3.0** — see [LICENSE](LICENSE).
