# DCS Datalink Bridge

Native C++20 Hook-loaded **Link-16 ↔ SADL (`BACN`)** RF gateway for **DCS World 2.9.x (`bin-mt` Win64)**.

> Looking to install, tag a unit, or tune settings? Start with **[`quick_start.md`](quick_start.md)** (single-page guide + all 47 config options).
> See **[`CHANGELOG.md`](CHANGELOG.md)** for full `v1.3.1`, `v1.3.0`, `v1.2.0`, `v1.1.0`, and `v1.0.0` release notes.

Modeled on the USAF Battlefield Airborne Communications Node (**BACN**), any living non-player AI air or ground unit whose Mission Editor **unit name or group name** contains `BACN` (case-insensitive substring match) automatically bridges five bidirectional tactical features with authentic `wRadio.dll` RF line-of-sight and terrain masking.

All files install strictly under `Saved Games\DCS*\` with **zero client-side mod requirement**, **zero `.miz` dependency**, and **zero modifications** to DCS `bin-mt\` or stock aircraft scripts.

---

## Features

### Feature 1 — Link-16 Air PPLIs to SADL (`L16 → SADL`)
Relays friendly Link-16 air PPLIs (`TADIL J,16` → `SADL J2.2`) so F-16C and F/A-18C flights appear on the A-10C / A-10C II TAD.

![Feature 1 — Link-16 Air PPLIs to SADL](docs/images/feature1_l16_ppli_to_sadl.png)

### Feature 2 — Link-16 Hostile / Unknown Air Tracks to SADL (`L16 → SADL`)
Relays hostile and unknown air contacts (`TADIL J,23` + `TADIL J,91` Ext `0` → `SADL J3.2`, capped at `max_air_tracks = 24`).

![Feature 2 — Link-16 Hostile Air Tracks to SADL](docs/images/feature2_l16_tracks_to_sadl.png)

### Feature 3 — Link-16 Fighter TXDSG to SADL Mini-SPI (`L16 → SADL`)
Relays fighter target-sorting and lock indications (`TADIL J,54` TXDSG, plus optional `J,91` Ext `0` → `SADL J12.6` Mini-SPI with dashed ownership line from the fighter).

![Feature 3 — Link-16 Fighter TXDSG to SADL Mini-SPI](docs/images/feature3_l16_txdsg_to_sadl.png)

### Feature 4 — SADL Air PPLIs to Link-16 (`SADL → L16`)
Relays A-10C / A-10C II Air PPLI and platform status (`SADL J2.2` → `TADIL J,16` + `TADIL J,60` `"A10"`) to both F-16C HSD and F/A-18C SA displays.

**F-16C HSD**

![Feature 4 — SADL Air PPLIs to Link-16 (F-16C HSD)](docs/images/feature4_sadl_ppli_to_l16_f16.png)

**F/A-18C SA**

![Feature 4 — SADL Air PPLIs to Link-16 (F/A-18C SA)](docs/images/feature4_sadl_ppli_to_l16_fa18.png)

### Feature 5a — A-10C SPI & Hostile Ground to Link-16 (`SADL → L16`)
Relays A-10C SPI (`J12.6` → `TADIL J,54` `TXDSG` with dashed ownership line from the A-10C on **both** F-16C HSD and F/A-18C SA; optional `0 kt` `J,23` fallback via `a10_spi_emit_j23_fallback = true`) and hostile ground tracks (`J3.5`, `J12.0` → `0 kt` hostile `TADIL J,23`).

- **F-16C HSD setup:** Enter the bridged A-10C STN (`40xxx`, e.g., `40105` for SADL `0105`) on the DED `TNDL` page.
- **F/A-18C SA setup:** Ensure `TXDSG` (`PB 17`) is boxed on the `SA` page, slew the TDC cursor over the bridged A-10C PPLI, and press `MEMB` (`PB 2`) to display its `TADIL J,54` `TXDSG` dashed line and target marker.

**F-16C HSD**

![Feature 5a — A-10C SPI to Link-16 TXDSG (F-16C HSD)](docs/images/feature5a_sadl_spi_to_l16_f16.png)

**F/A-18C SA**

![Feature 5a — A-10C SPI to Link-16 TXDSG (F/A-18C SA)](docs/images/feature5a_sadl_spi_to_l16_fa18.png)

### Feature 5b — Friendly EPLRS Ground Units to Link-16 (`SADL → L16`, Opt-In)
Relays group-deduplicated friendly EPLRS ground leads (`K05.01` → `0 kt` friendly `TADIL J,23`, capped at `max_friendly_ground_groups = 16`). Disabled by default (`bridge_friendly_ground_to_l16 = false`) so ground units do not consume F/A-18C SA HAFU slots.

**F-16C HSD**

![Feature 5b — Friendly EPLRS Ground Units to Link-16 (F-16C HSD)](docs/images/feature5b_friendly_ground_to_l16_f16.png)

**F/A-18C SA**

![Feature 5b — Friendly EPLRS Ground Units to Link-16 (F/A-18C SA)](docs/images/feature5b_friendly_ground_to_l16_fa18.png)

---

## Quick Install

Download **`DCS_Datalink_Bridge_v1.3.1.msi`** (recommended) or the OvGME-ready **`DCS_Datalink_Bridge_v1.3.1.zip`** from [Releases](https://github.com/Hextopia/DCS-Datalink-Bridge/releases/latest).

### Option A — Windows `.msi` Installer (Recommended)
Double-click **`DCS_Datalink_Bridge_v1.3.1.msi`** (per-user, no admin prompt required), or run silently for dedicated servers:

```powershell
msiexec /i DCS_Datalink_Bridge_v1.3.1.msi /qn
```

### Option B — OvGME (Mod Manager)
1. Point OvGME's **Root folder** at your DCS **Saved Games** folder (`Saved Games\DCS\`, `DCS.openbeta\`, or your dedicated server `-w` profile). **Never** point OvGME at the main DCS World installation.
2. Drop **`DCS_Datalink_Bridge_v1.3.1.zip`** into your OvGME **Mods folder** (do **not** extract it).
3. Refresh OvGME and enable **`DCS_Datalink_Bridge_v1.3.1`**.

### Option C — Manual Drag & Drop
Extract `DCS_Datalink_Bridge_v1.3.1.zip`, open the `DCS_Datalink_Bridge_v1.3.1\` subfolder, and copy its `Mods` and `Scripts` folders into your DCS Saved Games directory.

See **[`quick_start.md`](quick_start.md)** for Mission Editor setup, all 47 hot-reloadable `Config\DatalinkBridge.lua` options, and troubleshooting.

---

## Build From Source (Visual Studio 2022 x64)

### Prerequisites
- Windows x64 with **Visual Studio 2022** (`cl.exe` v143, 64-bit MSVC C++20)
- **CMake >= 3.25**
- Python 3.10+ (optional, to package the `.msi` installer and OvGME `.zip`)

### 1. Configure & Build Release DLLs
```cmd
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

Release dynamic CRT (`/MD`, `_ITERATOR_DEBUG_LEVEL=0`, `NDEBUG`) and embedded debug info (`/Z7`) are enforced via `CMakeLists.txt` and `third_party/dcs-cpp-sdk-reference/cmake/DcsCppSdk.cmake`. `VERSION` is validated at configure time and compiled into `DatalinkBridge.dll` (`mod.version`).

### 2. Package the Windows `.msi` Installer & OvGME `.zip`
```powershell
python installer\build_installer.py
```

Outputs `dist\DCS_Datalink_Bridge_<version>.msi` and `dist\DCS_Datalink_Bridge_<version>.zip` (refuses to overwrite existing versions unless `--overwrite` is passed).

---

## Release Versioning Policy

The canonical version tag lives in [`VERSION`](VERSION) (`vMAJOR.MINOR.PATCH` or `vMAJOR.MINOR.PATCH-rcN`) and is stamped into both `DatalinkBridge.dll` (`DCS_BRIDGE_VERSION` / `mod.version`) and `Scripts/Hooks/DatalinkBridge-hook.lua` (`BRIDGE_VERSION`). Every release or test RC uses a distinct version tag; `dcs.log` logs the active version at startup and warns on any DLL/Hook version mismatch.

---

## Thank You & Open-Source Acknowledgments

Thank you to the open-source DCS modding and reverse-engineering projects whose research and headers made this project possible:

- **[Mysteryfx/NH90](https://github.com/Mysteryfx/NH90)** — Authentic `SDK_Perso` C++ declarations (`datalink_msg`, `wDatalinkCommunicator`, `wCommNetFlags`, `SADL_msgsParser`/`Packer`, `Mail::Stream`).
- **[Ethanw05/DCS-F22](https://github.com/Ethanw05/DCS-F22)** — Standalone Win64 EFM Link-16/IFF terminal implementation & `DCS-HOOKS-AND-BINDINGS.md`.
- **[pschiel/opsdcs](https://github.com/pschiel/opsdcs)** — `flying-carpet` standalone Link-16 `wDatalinkCommunicator` & transceiver configuration reference.
- **[CSQN-Mod-Team/armatak-dcs-gateway](https://github.com/CSQN-Mod-Team/armatak-dcs-gateway)** — C++20 Link-16, IDM, and `Cockpit_A10C.dll` `avSADL` gateway research.
- **[Jonitane/F16V-Pobit](https://github.com/Jonitane/F16V-Pobit)**, **[DCMii-viper/DCMii](https://github.com/DCMii-viper/DCMii)**, and **[DCMii-viper/dcmii-f16-server](https://github.com/DCMii-viper/dcmii-f16-server)** — Dual-transport `wCommNet::sendMessage` + `Mail::Stream` Link-16 capture patterns.
- **[SYNTAX-DCS/Pixelstorm-Mods](https://github.com/SYNTAX-DCS/Pixelstorm-Mods)** & **[SYNTAX-DCS/F14BU-HMD](https://github.com/SYNTAX-DCS/F14BU-HMD)** — `F-15EX / F-15IA` native Link-16 bridge patterns.
- **[YoloWingPixie/dcs-world-schema](https://github.com/YoloWingPixie/dcs-world-schema)** & **[Quaggles/dcs-lua-datamine](https://github.com/Quaggles/dcs-lua-datamine)** — Datalink descriptor schemas & Lua datamines.
- **[Bezemer98/steamvr-growler-overlay](https://github.com/Bezemer98/steamvr-growler-overlay)** — Cooperative EA-18G datalink/ESM reference.
- **[NIGos/dcs-control](https://github.com/NIGos/dcs-control)** — `DcsQvCull` RTTI vtable/pattern manifests & DRM safety rules.
- **[Community-A-4E/community-a4e-c](https://github.com/Community-A-4E/community-a4e-c)**, **[Nubs-dev/DCS-ILARTS](https://github.com/Nubs-dev/DCS-ILARTS)**, **[halfmanbear/HMB-DCS-F-117A-Nighthawk](https://github.com/halfmanbear/HMB-DCS-F-117A-Nighthawk)**, **[WWNyuu/vitezovi-mig29-mfd](https://github.com/WWNyuu/vitezovi-mig29-mfd)**, **[NettoZer0/AH-6L](https://github.com/NettoZer0/AH-6L)**, **[peniku/a-29b-BR](https://github.com/peniku/a-29b-BR)**, and **[BAAS-Dynamic/DCS-SK60-Mod](https://github.com/BAAS-Dynamic/DCS-SK60-Mod)** — Community native C++ DCS modules supporting `third_party/dcs-cpp-sdk-reference`.
