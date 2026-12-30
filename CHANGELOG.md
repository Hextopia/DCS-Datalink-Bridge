# Changelog

All notable changes to **DCS Datalink Bridge** are documented in this file.
Versions follow `vMAJOR.MINOR.PATCH` (and `vMAJOR.MINOR.PATCH-rcN` for release candidates).

---

## [v1.3.1] — 2026-12-29

### Fixed
- **F/A-18C SA `0 kt` Hostile Ground `TADIL J,23` Visibility:** Kept `entry.resolved_target_object_id` exclusively on `TADIL J,54` (`buildA10SpiTargetSorting`) and set `entry.track.object_id = 0u` on `TADIL J,23` ground/SPI entries (`handleSadlGroundMarker`) so `FA18C.dll` no longer drops stationary `0 kt` hostile ground tracks.
- **Verified F/A-18C `A-10C SPI → Link-16 TXDSG` Workflow & Showcase Image:** Confirmed in live DCS 2.9 that boxing `MEMB` (`PB 2`) on the bridged A-10C PPLI with `TXDSG` (`PB 17`) boxed causes `FA18C.dll` to render the native dashed `TADIL J,54` `TXDSG` line and target dot from the A-10C even with default `a10_spi_emit_j23_fallback = false`. Updated `docs/images/feature5a_sadl_spi_to_l16_fa18.png` and added cockpit subscription instructions for both F-16C (`DED TNDL` `40xxx`) and F/A-18C (`SA` `PB 2` `MEMB` + `PB 17` `TXDSG`) in `README.md` and `quick_start.md`.

---

## [v1.3.0] — 2026-12-29

### Major Functional Changes
- **Features Documentation & North-Up Showcase Captures:**
  - Renamed tactical **Flows** to **Features** across `README.md`, `quick_start.md`, release install guides, and configuration keys.
  - Added nine North-Up side-by-side live DCS showcase captures (`F10 Theater Map` + cockpit MFD with small callout notations) directly under Features 1–5b in `README.md` and `quick_start.md`, covering **both** F-16C HSD and F/A-18C SA displays for Features 4, 5a, and 5b.
- **Native OvGME Mod-Archive ZIP Format:**
  - `DCS_Datalink_Bridge_v1.3.0.zip` ships with an explicit `DCS_Datalink_Bridge_v1.3.0/` root directory entry, payload under `DCS_Datalink_Bridge_v1.3.0/Mods/...` and `Scripts/...`, numeric root `VERSION.txt`, and `README.txt` for direct drop-in OvGME support.
  - Added step-by-step **OvGME** installation instructions alongside `.msi` and manual drag-and-drop instructions.
- **Reproducible PE Debug Paths:**
  - Added `/PDBALTPATH:%_PDB%` on `DatalinkBridge.dll` and `DatalinkBridgeMsiCA.dll`.

### Config Key Renames (Backward-Compatible Aliases Preserved)
- Renamed `enable_flow*` and `prune_flow5b_player_threshold` to `enable_feature*` and `prune_feature5b_player_threshold` while keeping automatic legacy alias support in both `DatalinkBridge-hook.lua` and `DatalinkBridge.dll`.

### Fixed
- **Non-AWACS `KC-135 BACN` `77701` C2 Donor Heartbeat:** Gated `L16DonorHeartbeat` / `L16DonorStatus` emission on actual C++ Link-16 terminal ownership (`NodeDescriptor::l16_owned`) rather than DCS's Lua `hasAttribute("Link16")` flag, fixing `KC-135 BACN` failing to emit its `77701` donor PPLI to Link-16 fighter displays.
- **Sub-kHz SADL `AirKey` / `GatewayKey` Transceiver Mirroring & MP `422.75 MHz` Anchor Advertisement:** Reduced net-frequency deduplication tolerance from `2000 Hz` to `0.5 Hz` (`isSameDatalinkNetFreq`) and advertised missing SADL nets including `422.75 MHz` onto sub-kHz AI SADL anchors (`shouldAdvertiseMpSadlFreq`) so human A-10C `J12.6` SPI packets are received cleanly across MP clients.

---

## [v1.2.0] — 2026-12-29

### Major Functional Changes
- **Native 64-Bit Windows `.msi` Installer (`DCS_Datalink_Bridge_v1.2.0.msi`):**
  - Replaced the legacy PowerShell installer script (`Scripts/install_to_saved_games.ps1`) with a self-contained native Windows Installer package built offline with `msi.dll`, `makecab.exe`, and a static `/MT` C++20 CustomAction helper DLL (`DatalinkBridgeMsiCA.dll`).
  - **GUI Setup Wizard:** Auto-detects the Windows `Saved Games` Known Folder (`DCS.openbeta`, `DCS`, `DCS.dcs_serverrelease`, or previous install path from `HKCU\Software\Hextopia\DCS Datalink Bridge`), provides a native folder picker (`IFileOpenDialog`), and supports Repair/Remove maintenance mode.
  - **Main-DCS-Install Safety Guard:** Rejects any directory containing `bin-mt\DCS.exe`, `bin\DCS.exe`, or `DCS.exe` in both GUI and silent modes (`ValidateDcsInstallDirUI` / `ValidateDcsInstallDirExec`).
  - **Per-User, Non-Elevated & Silent Dedicated Server Support:** Installs without administrator elevation (`MSIINSTALLPERUSER = 1`), supports automated headless installs (`msiexec /i DCS_Datalink_Bridge_v1.2.0.msi /qn` and custom `INSTALLDIR="..."`), supports automatic major upgrades with downgrade blocking, and registers clean uninstall under **Windows Settings → Apps → Installed apps**.

### Removed
- Removed `Scripts/install_to_saved_games.ps1` in favor of the `.msi` installer.

---

## [v1.1.0] — 2026-12-29

### Major Functional Changes
- **Bidirectional Donor-Owned SPI / TXDSG Ownership Lines (`SADL J12.6 ↔ TADIL J,54`):**
  - F-16C / F/A-18C `TADIL J,54` target-sorting designations (and optional `J,91` Ext `0` STT locks when `j91_emits_mini_spi = true`) render on A-10C / A-10C II TAD as wedding-cake **`J12.6` Mini-SPIs with dashed lines** from the originating fighter.
  - A-10C `J12.6` SPI designations translate directly to **`TADIL J,54`** tied to the A-10C's bridged `J,16` PPLI (`a10_spi_l16_sorting_env`, `a10_spi_resolve_target_object`, optional legacy `a10_spi_emit_j23_fallback`), so F-16C HSD renders a true TXDSG with a dashed ownership line back to the A-10C.
- **Standalone Non-AWACS `BACN` C2 Donor PPLI & Multi-Frequency Transceiver Mirroring:**
  - Non-AWACS relays (`KC-135`, `MQ-9`, `M1097 Avenger`) now publish valid C2 donor PPLIs and mirror active transceiver frequencies so zero-mod fighter clients receive A-10C PPLIs and surveillance tracks without requiring an airborne AWACS.
- **Large-Mission Scale Hardening & Hot-Reload Configuration:**
  - Added `Saved Games\DCS*\Config\DatalinkBridge.lua` override file with automatic **10-second in-mission hot-reload** (all 47 `BridgeConfig` options).
  - Upgraded SSE entity synchronization from full polling to incremental **`O(delta)` streaming** (`update_mission_entities`) with round-robin silent-despawn reaping.
  - Added per-feature pruning toggles, coalition-wide `0x400` TX budgets (`coalition_max_tx_msgs_per_sec = 64`, `coalition_max_tx_burst_per_tick = 20`), active `BACN` node cap (`max_active_bacn_nodes_per_coalition = 4`), `160 NM` air-track range filter (`max_air_track_range_nm`), cross-node MP mail deduplication (`dedup_mp_mail_across_nodes`), and **3-tier adaptive graceful degradation** driven by player count (`12 / 16 / 32`) and microsecond step CPU budgets (`750 / 1500 µs`).
- **Semantic / Release-Candidate Versioning:**
  - Added canonical repo-root `VERSION` validated by CMake and embedded into `DatalinkBridge.dll` (`mod.version`), matched by `BRIDGE_VERSION` in `DatalinkBridge-hook.lua` with startup logging and mismatch warnings.

### Minor Functional Changes & Tuning
- Faster default refresh cadences: `step_interval_sec = 0.25`, `ppli_cadence_sec = 1.5`, `air_contact_cadence_sec = 1.5`, `mini_spi_cadence_sec = 1.0`, `heartbeat_cadence_sec = 5.0`, `status_cadence_sec = 15.0`, `hostile_ground_cadence_sec = 2.0`, `friendly_ground_cadence_sec = 5.0`, `max_tx_msgs_per_sec = 48`, `max_tx_burst_per_tick = 16`.
- Defaulted `bridge_friendly_ground_to_l16 = false` (opt-in) so friendly EPLRS ground units do not crowd F/A-18C SA primary HAFU slots.
- Added `JF-17` and `E-2D` native Link-16 entity detection and `S_EVENT_PLAYER_LEAVE_UNIT` re-attachment for Combined Arms ground units.

### Bug Fixes
- Fixed use-after-free crash when a borrowed `E-3A BACN` is destroyed mid-mission and a new ground repeater (`M1097 BACN`) spawns immediately after.
- Captured `0x13C9` (`Mail::Stream`) network frames and resolved `senderID = 0` attribution so remote zero-mod multiplayer clients reliably transmit into the bridge.
- Fixed 19-bit `TN19` octal track-number encoding/parsing differences between F-16C and F/A-18C Link-16 packets.
- Eliminated duplicate AI friendly tracks on SADL via dual-stack native participant deduplication, and prevented `E-3A BACN` from joining the A-10C pilot's own SADL flight group (`prevent_sadl_group_join = true`).
- Fixed track reappearing/disappearing flicker on F/A-18C SA and replaced growing trails of duplicate surface tracks during A-10C SPI slews with a single persistent track identity.
- Prevented hostile air tracks from being crowded into low-priority MSI `+` symbols on the F/A-18C SA page.
- Fixed SADL air-track timeout/expiry so unrefreshed hostile/unknown tracks drop cleanly after `E-3A BACN` destruction.
- Codebase hardening and reduction across C++20 and Lua 5.1 keeping `/W4 /WX` clean.

---

## [v1.0.0] — 2026-12-28 (Initial Release)

### Major Functional Changes
- **Architecture C Host/Server-Only Mod:** Native C++20 `DatalinkBridge.dll` loaded via `Saved Games\DCS*\Scripts\Hooks\DatalinkBridge-hook.lua` (`package.loadlib`), requiring zero client-side installation, zero `.miz` mod dependency, and zero changes to DCS `bin-mt\` or stock aircraft scripts.
- **5-Feature Bidirectional Link-16 ↔ SADL Core:** Friendly air PPLIs (`J,16 ↔ J2.2`), hostile/unknown air tracks (`J,23`/`J,91 → J3.2`), fighter locked-target cues (`J,91 → J12.6` Mini-SPI), hostile ground / A-10C SPI (`J12.6`/`J3.5`/`J12.0 → 0 kt J,23`), and group-deduplicated friendly EPLRS ground (`K05.01 → 0 kt J,23`).
- **Authentic `wRadio.dll` RF Transport & AWACS Borrowing:** `wDatalinkCommunicator`, `wTransiverOwner`, `DlinkNetSendTransiverStatusCmn`, and Win64 MSVC RTTI-verified shadow-vtable borrowing on stock `E-3A` AWACS aircraft.
- **Identity Mapping, Anti-Echo & Queue Protection:** Dedicated `OctalMapper` pools (`77701..77737` / `7701..7737`), anti-echo registry, `J,91` bounds validator, and Hornet `0x400` token-bucket TX rate limiter.
- **Event-Driven Hook & Installer:** `BACN` unit/group name tagging with mission lifecycle events and PowerShell installer (`Scripts/install_to_saved_games.ps1`).

### Bug Fixes & Initial Hardening
- Bridged DCS 2.9's isolated `"mission"` trigger VM into the Mission Scripting Environment via `a_do_script()`.
- Matched DCS 2.9.34 `SADL_msgsPacker` parameter ordering, altitude quantization, and non-colliding `J3.2` / `J3.5` sentinels.
- Replaced undocumented `ed_log` import with buffered `net.log` drain, aligned `LinkBase` stack storage, and enforced safe teardown across mission restarts.
- Gated `debug_*` exports behind `enable_test_hooks = false` and enforced Release `/MD` CRT (zero `*D.dll`).
