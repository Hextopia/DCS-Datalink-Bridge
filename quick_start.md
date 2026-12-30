# DCS Datalink Bridge — Quick Start & Configuration Guide

**DCS Datalink Bridge** (`v1.3.1`) is a native C++20 **Link-16 ↔ SADL (BACN)** RF gateway for **DCS World 2.9 (`bin-mt` Win64)**. It bridges F-16C / F/A-18C and A-10C / A-10C II datalinks with authentic `wRadio.dll` RF line-of-sight and terrain masking.

> **Host / Singleplayer / Dedicated Server only.** Remote multiplayer clients do **not** install anything. Zero modifications are made to DCS `bin-mt\`, stock aircraft scripts, or `.miz` mission files.

---

## 1. Install (60 Seconds)

Download **`DCS_Datalink_Bridge_v1.3.1.msi`** (recommended) or the OvGME-ready **`DCS_Datalink_Bridge_v1.3.1.zip`** from the [Releases](https://github.com/Hextopia/DCS-Datalink-Bridge/releases/latest) page.

### Option A — Windows `.msi` Installer (Recommended)
Double-click **`DCS_Datalink_Bridge_v1.3.1.msi`** to launch the setup wizard. It automatically detects your `Saved Games\DCS*` folder, provides a folder browser, and blocks accidental selection of the main DCS World installation.

For dedicated servers or automated installs:
```powershell
# Silent install (auto-detects Saved Games\DCS.openbeta / DCS / DCS.dcs_serverrelease)
msiexec /i DCS_Datalink_Bridge_v1.3.1.msi /qn

# Silent install to a specific Saved Games folder
msiexec /i DCS_Datalink_Bridge_v1.3.1.msi INSTALLDIR="C:\Users\<You>\Saved Games\DCS.openbeta" /qn
```

### Option B — OvGME (Mod Manager)
1. Configure your OvGME **Root folder** to point to your DCS **Saved Games** folder (`DCS`, `DCS.openbeta`, or your dedicated server `-w` profile). **Never** point OvGME at the main DCS World installation folder.
2. Copy **`DCS_Datalink_Bridge_v1.3.1.zip`** directly into your OvGME **Mods folder** (do **not** extract it). The archive includes an explicit `DCS_Datalink_Bridge_v1.3.1/` root entry plus `VERSION.txt` and `README.txt` for native OvGME detection.
3. Refresh OvGME and enable **`DCS_Datalink_Bridge_v1.3.1`**.

### Option C — Manual Drag & Drop
Extract `DCS_Datalink_Bridge_v1.3.1.zip`, open the `DCS_Datalink_Bridge_v1.3.1\` subfolder, and copy its `Mods/` and `Scripts/` folders into your Saved Games DCS folder:
```text
Saved Games\DCS*\
├── Mods\tech\DCS_Datalink_Bridge\bin\DatalinkBridge.dll
└── Scripts\Hooks\DatalinkBridge-hook.lua
```

### Uninstall
- **If installed via `.msi`:** Open **Windows Settings → Apps → Installed apps → DCS Datalink Bridge → Uninstall** (or run `msiexec /x DCS_Datalink_Bridge_v1.3.1.msi /qn`).
- **If installed via OvGME:** Disable **`DCS_Datalink_Bridge_v1.3.1`** in OvGME.
- **If installed manually:** Delete `Saved Games\DCS*\Scripts\Hooks\DatalinkBridge-hook.lua` and `Saved Games\DCS*\Mods\tech\DCS_Datalink_Bridge\`.

---

## 2. Mission Editor Setup (`BACN` Tagging)

1. Place any living **BLUE** or **RED** AI air or ground unit (e.g., `E-3A`, `KC-135`, `MQ-9`, `M1097 Avenger`). `NEUTRAL` units and human player slots are ignored automatically.
2. Add **`BACN`** (case-insensitive) anywhere in the **Unit Name** or **Group Name** (examples: `E-3A BACN`, `KC-135 bacn 1`, `MQ-9 BACN Relay`, `M1097 BACN`).
3. **Standalone non-AWACS donor note:** When a friendly AWACS emitter is in RF LOS (`<= 30 s`), hostile ground `TADIL J,23` markers auto-attribute to that AWACS donor. If there is **no** friendly AWACS in RF LOS (e.g., a lone `KC-135 BACN` or `M1097 BACN`), add bridge Link-16 STN **`77701`** (pool `77701..77737`) to fighter Link-16 donor slots in the Mission Editor.

---

## 3. Features & What Pilots See

### Feature 1 — Link-16 Air PPLIs to SADL (`L16 → SADL`)
Friendly F-16C / F/A-18C Air PPLIs (`TADIL J,16`) appear on the A-10C / A-10C II TAD (`SADL J2.2`).

![Feature 1 — Link-16 Air PPLIs to SADL](docs/images/feature1_l16_ppli_to_sadl.png)

### Feature 2 — Link-16 Hostile / Unknown Air Tracks to SADL (`L16 → SADL`)
Enemy and unknown air contacts (`TADIL J,23` + `J,91` Ext `0`) relay to A-10C TAD (`SADL J3.2`, capped at `24`).

![Feature 2 — Link-16 Hostile Air Tracks to SADL](docs/images/feature2_l16_tracks_to_sadl.png)

### Feature 3 — Link-16 Fighter TXDSG to SADL Mini-SPI (`L16 → SADL`)
Fighter `J,54` TXDSG designations (or optional `J,91` STT locks) appear on A-10C TAD as wedding-cake **`J12.6` Mini-SPIs with dashed ownership lines** from the originating fighter.

![Feature 3 — Link-16 Fighter TXDSG to SADL Mini-SPI](docs/images/feature3_l16_txdsg_to_sadl.png)

### Feature 4 — SADL Air PPLIs to Link-16 (`SADL → L16`)
A-10C / A-10C II Air PPLIs (`SADL J2.2`) appear on both F-16C HSD and F/A-18C SA (`TADIL J,16` + `J,60` `"A10"`).

**F-16C HSD**

![Feature 4 — SADL Air PPLIs to Link-16 (F-16C HSD)](docs/images/feature4_sadl_ppli_to_l16_f16.png)

**F/A-18C SA**

![Feature 4 — SADL Air PPLIs to Link-16 (F/A-18C SA)](docs/images/feature4_sadl_ppli_to_l16_fa18.png)

### Feature 5a — A-10C SPI & Hostile Ground to Link-16 (`SADL → L16`)
A-10C `J12.6` SPI designations appear as **`TADIL J,54` `TXDSG` with dashed ownership lines** from the A-10C on **both** F-16C HSD and F/A-18C SA, and hostile ground tracks (`J3.5`/`J12.0`) appear as `0 kt` `TADIL J,23` (optional `a10_spi_emit_j23_fallback = true`).

- **F-16C HSD:** Enter the bridged A-10C STN (`40xxx`, e.g., `40105` for SADL `0105`) on the DED `TNDL` page.
- **F/A-18C SA:** Ensure `TXDSG` (`PB 17`) is boxed on the `SA` page, slew the TDC cursor over the bridged A-10C PPLI, and press `MEMB` (`PB 2`) to subscribe to its `TADIL J,54` `TXDSG` dashed line and target marker.

**F-16C HSD**

![Feature 5a — A-10C SPI to Link-16 TXDSG (F-16C HSD)](docs/images/feature5a_sadl_spi_to_l16_f16.png)

**F/A-18C SA**

![Feature 5a — A-10C SPI to Link-16 TXDSG (F/A-18C SA)](docs/images/feature5a_sadl_spi_to_l16_fa18.png)

### Feature 5b — Friendly EPLRS Ground Units to Link-16 (`SADL → L16`, Opt-In)
Optional relay of group-deduplicated friendly EPLRS ground leads (`K05.01` → `0 kt` `J,23`). Default `false` so friendly ground units do not consume fighter SA HAFU slots.

**F-16C HSD**

![Feature 5b — Friendly EPLRS Ground Units to Link-16 (F-16C HSD)](docs/images/feature5b_friendly_ground_to_l16_f16.png)

**F/A-18C SA**

![Feature 5b — Friendly EPLRS Ground Units to Link-16 (F/A-18C SA)](docs/images/feature5b_friendly_ground_to_l16_fa18.png)

- **Verify in `Saved Games\DCS*\Logs\dcs.log`:**
  - `[DatalinkBridge-hook] Loaded ...\DatalinkBridge.dll (v1.3.1)`
  - `[DatalinkBridge] CodecSelfTest PASS`
  - `[DatalinkBridge] Borrowed existing ...` *(when using a stock `E-3A BACN`)*

---

## 4. Complete Configuration Reference (All 47 Options)

To override defaults **without editing the hook script**, create `Saved Games\DCS*\Config\DatalinkBridge.lua` returning a Lua table. The hook **hot-reloads** changes automatically every `10 s` in-mission:

```lua
-- Saved Games\DCS.openbeta\Config\DatalinkBridge.lua
return {
    tag_token = "BACN",
    bridge_friendly_ground_to_l16 = false,
    max_air_tracks = 24,
    adaptive_load_shedding = true,
}
```

> **Backward compatibility:** Legacy `*_flow*` keys from `v1.2.0` and earlier are automatically mapped to their new `*_feature*` names (canonical `*_feature*` takes precedence if both are specified).

### Core Tagging, Master Switch & Per-Feature Toggles (8 options)

| Key | Type | Default | Range / Values | Description |
|---|---|---|---|---|
| `tag_token` | `string` | `"BACN"` | non-empty (uppercased) | Case-insensitive substring matched against AI unit name or group name. |
| `enable_bridge` | `bool` | `true` | `true` / `false` | Master switch to enable or pause all bridge relaying. |
| `enable_feature1_l16_ppli_to_sadl` | `bool` | `true` | `true` / `false` | Feature 1: Relay friendly Link-16 air PPLIs (`J,16`) to SADL (`J2.2`). *(Alias: `enable_flow1_l16_ppli_to_sadl`)* |
| `enable_feature2_l16_tracks_to_sadl` | `bool` | `true` | `true` / `false` | Feature 2: Relay hostile/unknown Link-16 air tracks (`J,23`/`J,91`) to SADL (`J3.2`). *(Alias: `enable_flow2_l16_tracks_to_sadl`)* |
| `enable_feature3_l16_target_sorting_to_sadl` | `bool` | `true` | `true` / `false` | Feature 3: Relay fighter TXDSG/lock cues (`J,54`/`J,91`) to SADL (`J12.6` Mini-SPI). *(Alias: `enable_flow3_l16_target_sorting_to_sadl`)* |
| `enable_feature4_sadl_ppli_to_l16` | `bool` | `true` | `true` / `false` | Feature 4: Relay A-10C SADL PPLIs (`J2.2`) to Link-16 (`J,16` + `J,60` `"A10"`). *(Alias: `enable_flow4_sadl_ppli_to_l16`)* |
| `enable_feature5a_sadl_spi_to_l16` | `bool` | `true` | `true` / `false` | Feature 5a: Relay A-10C SPI (`J12.6`) to Link-16 TXDSG (`J,54`). *(Alias: `enable_flow5a_sadl_spi_to_l16`)* |
| `enable_feature5a_hostile_ground_to_l16` | `bool` | `true` | `true` / `false` | Feature 5a: Relay hostile ground tracks (`J3.5`/`J12.0`) as `0 kt` `TADIL J,23`. *(Alias: `enable_flow5a_hostile_ground_to_l16`)* |

### Timing, Cadences & Expiry (10 options)

| Key | Type | Default | Range / Values | Description |
|---|---|---|---|---|
| `step_interval_sec` | `number` | `0.25` | `0.01..5.0` | Bridge simulation tick interval in model seconds (`wTime::GetModelTime()`). |
| `track_expiry_sec` | `number` | `30.0` | `0.1..600.0` | Timeout before unrefreshed tracks expire from bridge state. |
| `mini_spi_expiry_sec` | `number` | `6.0` | `0.1..120.0` | Timeout for active donor Mini-SPI / TXDSG ownership cues. |
| `heartbeat_cadence_sec` | `number` | `5.0` | `0.1..120.0` | Ownship SADL heartbeat cadence (`7701..7737`). |
| `ppli_cadence_sec` | `number` | `1.5` | `0.1..120.0` | Air PPLI relay cadence (`SADL J2.2` / `TADIL J,16`). |
| `air_contact_cadence_sec` | `number` | `1.5` | `0.1..120.0` | Hostile/unknown air contact relay cadence (`SADL J3.2`). |
| `mini_spi_cadence_sec` | `number` | `1.0` | `0.1..120.0` | Active Mini-SPI / TXDSG refresh cadence (`J12.6` / `J,54`). |
| `status_cadence_sec` | `number` | `15.0` | `0.1..120.0` | Platform status cadence (`TADIL J,60` `"A10"`). |
| `hostile_ground_cadence_sec` | `number` | `2.0` | `0.1..120.0` | Hostile ground / fallback `J,23` SPI refresh cadence. |
| `friendly_ground_cadence_sec` | `number` | `5.0` | `0.1..120.0` | Friendly EPLRS group-lead relay cadence (`K05.01` → `0 kt` `J,23`). |

### SPI / TXDSG Translation, Lock Filtering & SADL Group Safety (8 options)

| Key | Type | Default | Range / Values | Description |
|---|---|---|---|---|
| `a10_spi_l16_sorting_env` | `int` | `5` | `1`, `3`, or `5` | Link-16 `J,54` target-sorting environment code for A-10C SPI (`5` = land/surface). |
| `a10_spi_resolve_target_object` | `bool` | `true` | `true` / `false` | Resolve A-10C SPI coordinates to a nearby world `ObjectID` for cleaner fighter TXDSG locking. |
| `a10_spi_emit_j23_fallback` | `bool` | `false` | `true` / `false` | Also emit a legacy `0 kt` hostile `TADIL J,23` marker alongside `J,54` SPI. |
| `j91_emits_mini_spi` | `bool` | `false` | `true` / `false` | Emit `J12.6` Mini-SPI cues from `J,91` Ext `0` air-lock reports (in addition to `J,54` TXDSG). |
| `lock_field_index` | `int` | `-1` | `-1..10` | `J,91` Ext `0` CSV field index for lock-bit filtering; `-1` disables field filtering. |
| `lock_field_mask` | `uint32` | `0` | bitmask | Bitmask applied when `lock_field_index >= 0`. |
| `prevent_sadl_group_join` | `bool` | `true` | `true` / `false` | Prevents `BACN` nodes from appearing inside a human A-10C's own SADL flight group. |
| `bridge_friendly_ground_to_l16` | `bool` | `false` | `true` / `false` | Feature 5b opt-in: relay friendly EPLRS ground groups (`K05.01`) to Link-16 (uses SA HAFU slots). |

### Track Caps, Range Filter & `0x400` TX Rate Budgets (8 options)

| Key | Type | Default | Range / Values | Description |
|---|---|---|---|---|
| `max_air_tracks` | `int` | `24` | `1..256` | Cap on simultaneous hostile/unknown `J3.2` air tracks relayed to SADL. |
| `max_air_track_range_nm` | `number` | `160.0` | `0.0..2000.0` | Max air-track relay distance in NM from active node (`0.0` disables range pruning). |
| `max_friendly_ground_groups` | `int` | `16` | `1..128` | Cap on deduplicated friendly `K05.01` ground groups bridged to Link-16. |
| `max_tx_msgs_per_sec` | `int` | `48` | `1..500` | Per-node combined token-bucket TX limit (protects F/A-18C `0x400` receive queue). |
| `max_tx_burst_per_tick` | `int` | `16` | `1..100` | Max TX messages drained per tick per node. |
| `max_active_bacn_nodes_per_coalition` | `int` | `4` | `1..31` | Cap on simultaneously active `BACN` relay nodes per coalition. |
| `coalition_max_tx_msgs_per_sec` | `int` | `64` | `1..500` | Shared coalition-wide TX budget across all `BACN` nodes. |
| `coalition_max_tx_burst_per_tick` | `int` | `20` | `1..100` | Shared coalition-wide per-tick TX burst cap. |

### 3-Tier Adaptive Load Shedding & Step CPU Budgets (6 options)

| Key | Type | Default | Range / Values | Description |
|---|---|---|---|---|
| `adaptive_load_shedding` | `bool` | `true` | `true` / `false` | Enables automatic cadence relaxation and feature pruning under heavy player/CPU load. |
| `prune_feature5b_player_threshold` | `int` | `12` | `0..1000` | Active player count at which Feature 5b (friendly ground) is automatically pruned (`0` disables). *(Alias: `prune_flow5b_player_threshold`)* |
| `degrade_tier1_player_threshold` | `int` | `16` | `0..1000` | Player count triggering Tier-1 degradation (relaxed cadences, tighter track caps). |
| `degrade_tier2_player_threshold` | `int` | `32` | `0..1000` | Player count triggering Tier-2 degradation (core PPLI & air/SPI priority only). |
| `step_budget_warn_us` | `int` | `750` | `50..50000` | Step CPU duration (µs) that triggers Tier-1 load shedding. |
| `step_budget_crit_us` | `int` | `1500` | `100..100000` | Step CPU duration (µs) that triggers Tier-2 load shedding (clamped `>= step_budget_warn_us`). |

### Multiplayer Replication, Fallback Safety & Diagnostics (7 options)

| Key | Type | Default | Range / Values | Description |
|---|---|---|---|---|
| `mp_mail_fallback` | `string`/`bool` | `"auto"` | `"auto"`, `true`/`"on"`/`"force_on"`, `false`/`"off"`/`"force_off"` | `"auto"` uses `wDatalinkCommunicator::send_msg` and falls back to `wCommMail::sendDlnkMessage` when `term->comm == nullptr`; `true` always uses `sendDlnkMessage`; `false` disables fallback. |
| `mp_mail_los_check` | `bool` | `false` | `true` / `false` | Enables geometric radio-horizon check when sending via `wCommMail::sendDlnkMessage`. |
| `dedup_mp_mail_across_nodes` | `bool` | `true` | `true` / `false` | Suppresses duplicate `wCommMail` transmissions across multiple co-coalition `BACN` nodes. |
| `allow_human_relay` | `bool` | `false` | `true` / `false` | Allows SP-only fallback scan to attach to a human aircraft if `net.dostring_in` is unavailable. |
| `allow_unsafe_mp_fallback` | `bool` | `false` | `true` / `false` | MP safety guard: keeps unsafe C++ name-scan fallback disabled when `net.dostring_in` is blocked. |
| `log_j91_diagnostics` | `bool` | `false` | `true` / `false` | Rate-limited diagnostic logging for live `TADIL J,91` / `J,23` / `J,54` captures. |
| `enable_test_hooks` | `bool` | `false` | `true` / `false` | Exposes Lua diagnostic introspection functions (`debug_*`). Keep `false` in normal play. |

---

## 5. Thank You & Open-Source Acknowledgments

Huge thanks to the DCS modding, reverse-engineering, and open-source communities whose research and headers made **DCS Datalink Bridge** possible:

### Datalink, `wRadio.dll` & `Cockpit_A10C.dll` Research
- **[Mysteryfx/NH90](https://github.com/Mysteryfx/NH90)** — Authentic `SDK_Perso` C++ declarations for `datalink_msg`, `wDatalinkCommunicator`, `wCommNetFlags`, `SADL_msgsParser`/`Packer`, and `Mail::Stream`.
- **[Ethanw05/DCS-F22](https://github.com/Ethanw05/DCS-F22)** — Standalone Win64 EFM Link-16/IFF terminal implementation and the `DCS-HOOKS-AND-BINDINGS.md` verified export catalog.
- **[pschiel/opsdcs](https://github.com/pschiel/opsdcs)** — `flying-carpet` standalone Link-16 `wDatalinkCommunicator` and transceiver descriptor reference.
- **[CSQN-Mod-Team/armatak-dcs-gateway](https://github.com/CSQN-Mod-Team/armatak-dcs-gateway)** — C++20 `wDatalinkCommunicator::receive_msg` Link-16, Apache IDM, and `Cockpit_A10C.dll` `avSADL` gateway research.
- **[Jonitane/F16V-Pobit](https://github.com/Jonitane/F16V-Pobit)**, **[DCMii-viper/DCMii](https://github.com/DCMii-viper/DCMii)**, and **[DCMii-viper/dcmii-f16-server](https://github.com/DCMii-viper/dcmii-f16-server)** — Dual-transport `wCommNet::sendMessage` + `Mail::Stream` Link-16 capture patterns.
- **[SYNTAX-DCS/Pixelstorm-Mods](https://github.com/SYNTAX-DCS/Pixelstorm-Mods)** & **[SYNTAX-DCS/F14BU-HMD](https://github.com/SYNTAX-DCS/F14BU-HMD)** — `F-15EX / F-15IA` native Link-16 contact/donor bridge patterns.
- **[YoloWingPixie/dcs-world-schema](https://github.com/YoloWingPixie/dcs-world-schema)** & **[Quaggles/dcs-lua-datamine](https://github.com/Quaggles/dcs-lua-datamine)** — DCS World datalink descriptor schemas and Lua datamines.
- **[Bezemer98/steamvr-growler-overlay](https://github.com/Bezemer98/steamvr-growler-overlay)** — Cooperative EA-18G datalink/ESM networking reference.

### DCS World 2.9 Win64 C++20 SDK & ABI Verification
- **[NIGos/dcs-control](https://github.com/NIGos/dcs-control)** — `DcsQvCull` RTTI vtable/pattern manifests and DRM symbol safety rules.
- **[Community-A-4E/community-a4e-c](https://github.com/Community-A-4E/community-a4e-c)**, **[Nubs-dev/DCS-ILARTS](https://github.com/Nubs-dev/DCS-ILARTS)**, **[halfmanbear/HMB-DCS-F-117A-Nighthawk](https://github.com/halfmanbear/HMB-DCS-F-117A-Nighthawk)**, **[WWNyuu/vitezovi-mig29-mfd](https://github.com/WWNyuu/vitezovi-mig29-mfd)**, **[NettoZer0/AH-6L](https://github.com/NettoZer0/AH-6L)**, **[peniku/a-29b-BR](https://github.com/peniku/a-29b-BR)**, and **[BAAS-Dynamic/DCS-SK60-Mod](https://github.com/BAAS-Dynamic/DCS-SK60-Mod)** — Community native C++ DCS modules that informed `third_party/dcs-cpp-sdk-reference` import libraries and ABI checks.
