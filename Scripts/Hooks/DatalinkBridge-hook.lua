-- DCS Datalink Bridge — Event-Driven GameGUI Hook (Lua 5.1)
-- Installed to: Saved Games/DCS/Scripts/Hooks/DatalinkBridge-hook.lua
-- Loads native DLL: Saved Games/DCS/Mods/tech/DCS_Datalink_Bridge/bin/DatalinkBridge.dll

local DEFAULT_CONFIG = {
    tag_token = "BACN",
    step_interval_sec = 0.25,
    track_expiry_sec = 30.0,
    mini_spi_expiry_sec = 6.0,
    heartbeat_cadence_sec = 5.0,
    ppli_cadence_sec = 1.5,
    air_contact_cadence_sec = 1.5,
    mini_spi_cadence_sec = 1.0,
    status_cadence_sec = 15.0,
    hostile_ground_cadence_sec = 2.0,
    friendly_ground_cadence_sec = 5.0,
    max_friendly_ground_groups = 16,
    max_air_tracks = 24,
    max_tx_msgs_per_sec = 48,
    max_tx_burst_per_tick = 16,
    allow_human_relay = false,
    allow_unsafe_mp_fallback = false,
    mp_mail_fallback = "auto",
    mp_mail_los_check = false,
    log_j91_diagnostics = false,
    enable_test_hooks = false,
    j91_emits_mini_spi = false,
    bridge_friendly_ground_to_l16 = false,
    lock_field_index = -1,
    lock_field_mask = 0,
    enable_bridge = true,
    enable_feature1_l16_ppli_to_sadl = true,
    enable_feature2_l16_tracks_to_sadl = true,
    enable_feature3_l16_target_sorting_to_sadl = true,
    enable_feature4_sadl_ppli_to_l16 = true,
    enable_feature5a_sadl_spi_to_l16 = true,
    enable_feature5a_hostile_ground_to_l16 = true,
    a10_spi_emit_j23_fallback = false,
    prevent_sadl_group_join = true,
    a10_spi_l16_sorting_env = 5,
    a10_spi_resolve_target_object = true,
    max_active_bacn_nodes_per_coalition = 4,
    coalition_max_tx_msgs_per_sec = 64,
    coalition_max_tx_burst_per_tick = 20,
    dedup_mp_mail_across_nodes = true,
    max_air_track_range_nm = 160.0,
    adaptive_load_shedding = true,
    prune_feature5b_player_threshold = 12,
    degrade_tier1_player_threshold = 16,
    degrade_tier2_player_threshold = 32,
    step_budget_warn_us = 750,
    step_budget_crit_us = 1500,
}

local LEGACY_CONFIG_ALIASES = {
    enable_flow1_l16_ppli_to_sadl = "enable_feature1_l16_ppli_to_sadl",
    enable_flow2_l16_tracks_to_sadl = "enable_feature2_l16_tracks_to_sadl",
    enable_flow3_l16_target_sorting_to_sadl = "enable_feature3_l16_target_sorting_to_sadl",
    enable_flow4_sadl_ppli_to_l16 = "enable_feature4_sadl_ppli_to_l16",
    enable_flow5a_sadl_spi_to_l16 = "enable_feature5a_sadl_spi_to_l16",
    enable_flow5a_hostile_ground_to_l16 = "enable_feature5a_hostile_ground_to_l16",
    prune_flow5b_player_threshold = "prune_feature5b_player_threshold",
}

local function clone_config(src)
    local dst = {}
    for k, v in pairs(src) do dst[k] = v end
    return dst
end

local CONFIG = clone_config(DEFAULT_CONFIG)
local BRIDGE_VERSION = "v1.3.1"
local POLL_INTERVAL_SEC, RETRY_SYNC_INTERVAL_SEC = 0.5, 2.0
local STEP_ERR_LOG_INTERVAL_SEC, INSTALL_RETRY_INTERVAL_SEC = 5.0, 1.0
local CONFIG_RELOAD_INTERVAL_SEC, MAX_INSTALL_ATTEMPTS = 10.0, 6
local DLL_RELATIVE_PATH = "Mods\\tech\\DCS_Datalink_Bridge\\bin\\DatalinkBridge.dll"
local USER_CONFIG_RELATIVE_PATH = "Config\\DatalinkBridge.lua"
local LOG_PREFIX = "[DatalinkBridge-hook] "

local function log_info(msg)
    if type(net) == "table" and type(net.log) == "function" then net.log(LOG_PREFIX .. tostring(msg)) end
end

local function log_warn(msg)
    local text = LOG_PREFIX .. tostring(msg)
    if type(env) == "table" and type(env.warning) == "function" then pcall(env.warning, text) end
    if type(net) == "table" and type(net.log) == "function" then net.log("WARNING: " .. text) end
end

local function load_bridge_module()
    if type(lfs) ~= "table" or type(lfs.writedir) ~= "function" then
        log_warn("lfs.writedir unavailable; bridge disabled")
        return nil
    end
    local dll_path = lfs.writedir() .. DLL_RELATIVE_PATH
    local loader, load_err = package.loadlib(dll_path, "luaopen_DatalinkBridge")
    if not loader then
        log_warn("Failed to load " .. dll_path .. ": " .. tostring(load_err))
        return nil
    end
    local ok, mod = pcall(loader)
    if not ok or type(mod) ~= "table" then
        log_warn("luaopen_DatalinkBridge failed: " .. tostring(mod))
        return nil
    end
    local dll_ver = type(mod.version) == "string" and mod.version or nil
    if dll_ver and dll_ver ~= BRIDGE_VERSION then
        log_warn("Version mismatch: Hook is " .. BRIDGE_VERSION .. " but DLL is " .. dll_ver .. " (" .. dll_path .. ")")
    end
    log_info("Loaded " .. dll_path .. " (" .. (dll_ver or BRIDGE_VERSION) .. ")")
    return mod
end

local DatalinkBridge = load_bridge_module()
if not DatalinkBridge then
    return
end

local function escape_lua_string(s)
    s = tostring(s or "")
    s = string.gsub(s, "\\", "\\\\")
    s = string.gsub(s, '"', '\\"')
    s = string.gsub(s, "\r", "\\r")
    s = string.gsub(s, "\n", "\\n")
    s = string.gsub(s, "%z", "\\000")
    return '"' .. s .. '"'
end

-- Bridge into SSE via a_do_script() when running inside DCS 2.9's "mission" state.
local function wrap_sse_for_mission(sse_code, include_via)
    local d_via = include_via and "    if res == 'OK' then return 'OK|direct' end\n" or ""
    local a_via = include_via and "    if res == 'OK' then return 'OK|a_do_script' end\n" or ""
    return "do\n"
        .. "  local code = " .. escape_lua_string(sse_code) .. "\n"
        .. "  if type(world) == 'table' and type(world.addEventHandler) == 'function' then\n"
        .. "    local fn, err = loadstring(code, '@dcs_dl_sse')\n"
        .. "    if not fn then return '__LOAD_ERR__:' .. tostring(err) end\n"
        .. "    local ok, res = pcall(fn)\n"
        .. "    if not ok then return '__SSE_ERR__:' .. tostring(res) end\n"
        .. d_via .. "    return res == nil and '' or tostring(res)\n  end\n"
        .. "  if type(a_do_script) == 'function' then\n"
        .. "    local ok, res = pcall(a_do_script, code)\n"
        .. "    if not ok then return '__ADO_ERR__:' .. tostring(res) end\n"
        .. "    if res == nil then return '__ADO_NIL__' end\n"
        .. a_via .. "    return tostring(res)\n  end\n"
        .. "  return '__NO_SSE_BRIDGE__'\nend"
end

-- Precompiles polling closures on _G.__dcsDatalinkBridgeState to avoid 0.5s loadstring churn.
local function build_install_script(tag_token)
    local body = [=[
  local prev = _G.__dcsDatalinkBridgeState
  if type(prev) == 'table' and prev.handler and world and world.removeEventHandler then
    pcall(world.removeEventHandler, prev.handler)
  end
  local TAG = string.upper(__TAG__)
  if TAG == '' then TAG = 'BACN' end
  local state = {
    units = {}, dirty = true, entities = {}, dirty_upserts = {}, dirty_removes = {},
    pending_player_recheck = {}, full_resync = true, sweep_key = nil, handler = nil,
  }
  local AWACS_TYPES = { ['E-3A'] = true, ['E-2C'] = true, ['A-50'] = true, ['KJ-2000'] = true }
  local L16_TYPES = {
    ['E-3A'] = true, ['E-2C'] = true, ['E-2D'] = true,
    ['F-16C_50'] = true, ['FA-18C_hornet'] = true, ['JF-17'] = true,
  }
  local SADL_ONLY_PLAYER_TYPES = { ['A-10C'] = true, ['A-10C_2'] = true }
  local function matches_tag(name) return type(name) == 'string' and string.find(string.upper(name), TAG, 1, true) ~= nil end
  local function raw_index(o, k) return o[k] end
  local function safe_method(o, k)
    if not o then return nil end
    local ok, fn = pcall(raw_index, o, k)
    if ok and type(fn) == 'function' then return fn end
    return nil
  end
  local function mcall(o, k, arg)
    local fn = safe_method(o, k)
    if not fn then return false, nil end
    if arg ~= nil then return pcall(fn, o, arg) end
    return pcall(fn, o)
  end
  local function get_object_id(obj)
    if type(obj) ~= 'table' and type(obj) ~= 'userdata' then return nil end
    local ok, oid = mcall(obj, 'getObjectID')
    if ok and type(oid) == 'number' and oid > 0 then return oid end
    local ok_id, raw_id = pcall(raw_index, obj, 'id_')
    if ok_id and type(raw_id) == 'number' and raw_id > 0 then return raw_id end
    return nil
  end
  local function is_alive_unit(u)
    if not u then return false end
    local ok_ex, ex = mcall(u, 'isExist')
    if not ok_ex or not ex then return false end
    if Object and Object.Category and Object.Category.UNIT then
      local ok_cat, cat = false, nil
      if type(Object.getCategory) == 'function' then ok_cat, cat = pcall(Object.getCategory, u) end
      if not ok_cat then ok_cat, cat = mcall(u, 'getCategory') end
      if ok_cat and cat ~= Object.Category.UNIT then return false end
    end
    local ok_act, act = mcall(u, 'isActive')
    if ok_act and act == false then return false end
    local ok_l, life = mcall(u, 'getLife')
    return ok_l and type(life) == 'number' and life > 0
  end
  local function get_player_name(u)
    local fn_plr = safe_method(u, 'getPlayerName')
    if not fn_plr then return true, nil end
    return pcall(fn_plr, u)
  end
  local function sync_bacn_slot(oid, entry)
    if not oid then return end
    if entry and entry.is_bacn_tag and entry.no_player then
      if not state.units[oid] then
        state.units[oid] = entry
        state.dirty = true
      end
    elseif state.units[oid] then
      state.units[oid] = nil
      state.dirty = true
    end
  end
  local function sync_unit(u, mark_dirty)
    if not is_alive_unit(u) then return nil, nil end
    local ok_coal, coal = mcall(u, 'getCoalition')
    if not ok_coal or (coal ~= 1 and coal ~= 2) then return nil, nil end
    local oid = get_object_id(u)
    if not oid then return nil, nil end
    local grp_id, is_air, g_name = oid, false, nil
    local ok_g, grp = mcall(u, 'getGroup')
    if ok_g and grp then
      local ok_id, gid = mcall(grp, 'getID')
      if ok_id and type(gid) == 'number' and gid > 0 then grp_id = gid end
      local ok_gn, gn = mcall(grp, 'getName')
      if ok_gn then g_name = gn end
      if Group and Group.Category then
        local ok_gc, gcat = mcall(grp, 'getCategory')
        if ok_gc and (gcat == Group.Category.AIRPLANE or gcat == Group.Category.HELICOPTER) then is_air = true end
      end
    end
    local ok_un, u_name = mcall(u, 'getName')
    local ok_tn, tn = mcall(u, 'getTypeName')
    local tname = (ok_tn and type(tn) == 'string') and tn or nil
    local ok_a, ha = mcall(u, 'hasAttribute', 'AWACS')
    local ok_l, hl = mcall(u, 'hasAttribute', 'Link16')
    local is_awacs = (ok_a and ha == true) or (tname ~= nil and AWACS_TYPES[tname] == true)
    local raw_l16 = (ok_l and hl == true) or (tname ~= nil and L16_TYPES[tname] == true)
    local ok_plr, plr = get_player_name(u)
    local no_player = ok_plr and plr == nil
    local is_player = ok_plr and type(plr) == 'string' and plr ~= ''
    local entry = {
      unit = u, coalition = coal, group_id = grp_id, is_air = is_air,
      is_awacs = is_awacs, is_player = is_player, no_player = no_player,
      has_link16 = raw_l16 and not (is_player and tname and SADL_ONLY_PLAYER_TYPES[tname]),
      raw_has_link16 = raw_l16, type_name = tname,
      is_bacn_tag = matches_tag(ok_un and u_name or nil) or matches_tag(g_name),
    }
    state.entities[oid] = entry
    if mark_dirty then
      state.dirty_upserts[oid] = true
      state.dirty_removes[oid] = nil
    end
    sync_bacn_slot(oid, entry)
    return oid, entry
  end
  local function remove_entity(raw_oid)
    if state.units[raw_oid] then
      state.units[raw_oid] = nil
      state.dirty = true
    end
    if state.entities[raw_oid] then
      state.entities[raw_oid] = nil
      state.dirty_upserts[raw_oid] = nil
      state.dirty_removes[raw_oid] = true
      state.pending_player_recheck[raw_oid] = nil
    end
  end
  local function check_alive_and_player(entry)
    local u = entry and entry.unit
    if not is_alive_unit(u) then return false, false end
    local ok_plr, plr = get_player_name(u)
    if not ok_plr then return true, false end
    local now_no_plr = (plr == nil)
    local now_plr = (type(plr) == 'string' and plr ~= '')
    local now_l16 = entry.raw_has_link16 and not (now_plr and SADL_ONLY_PLAYER_TYPES[entry.type_name])
    if now_plr ~= entry.is_player or now_l16 ~= entry.has_link16 or now_no_plr ~= entry.no_player then
      entry.is_player, entry.no_player, entry.has_link16 = now_plr, now_no_plr, now_l16
      return true, true
    end
    return true, false
  end
  local function fmt_ent(oid, e)
    return string.format('%.0f,%d,%.0f,%d,%d,%d,%d', oid, e.coalition, e.group_id or oid,
      e.is_air and 1 or 0, e.is_awacs and 1 or 0, e.is_player and 1 or 0, e.has_link16 and 1 or 0)
  end
  local function collect_bacn()
    if not state.dirty then return '__CLEAN__' end
    state.dirty = false
    local out, stale = {}, {}
    for oid, entry in pairs(state.units) do
      local u, coal = entry and entry.unit, entry and entry.coalition
      local keep = false
      if u and (coal == 1 or coal == 2) and is_alive_unit(u) then
        local ok_plr, plr = get_player_name(u)
        local ok_pt, pt = mcall(u, 'getPoint')
        if ok_plr and plr == nil and ok_pt and type(pt) == 'table'
           and type(pt.x) == 'number' and type(pt.y) == 'number' and type(pt.z) == 'number' then
          out[#out + 1] = string.format('%.0f,%.2f,%.2f,%.2f,%d', oid, pt.x, pt.y, pt.z, coal)
          keep = true
        end
      end
      if not keep then stale[#stale + 1] = oid end
    end
    for i = 1, #stale do state.units[stale[i]] = nil end
    return (#out == 0) and '__EMPTY__' or table.concat(out, ';')
  end
  local function recheck_entry(oid, rem)
    local entry = state.entities[oid]
    if not entry then return true end
    local alive, changed = check_alive_and_player(entry)
    if not alive then
      remove_entity(oid)
      return true
    end
    if changed then
      state.dirty_upserts[oid] = true
      sync_bacn_slot(oid, entry)
    end
    if rem <= 1 then return true end
    state.pending_player_recheck[oid] = rem - 1
    return false
  end
  function state.poll(bacn_only)
    local bacn_res = collect_bacn()
    if bacn_only then return bacn_res end
    if next(state.pending_player_recheck) ~= nil then
      local done = {}
      for oid, rem in pairs(state.pending_player_recheck) do
        if recheck_entry(oid, rem) then done[#done + 1] = oid end
      end
      for i = 1, #done do state.pending_player_recheck[done[i]] = nil end
    end
    local k = state.sweep_key
    if k ~= nil and state.entities[k] == nil then k = nil end
    for _ = 1, 32 do
      local nk, entry = next(state.entities, k)
      if nk == nil then
        k = nil
        break
      end
      local alive, changed = check_alive_and_player(entry)
      if not alive then
        remove_entity(nk)
      else
        if changed then
          state.dirty_upserts[nk] = true
          sync_bacn_slot(nk, entry)
        end
        k = nk
      end
    end
    state.sweep_key = k
    local ent_res
    if state.full_resync then
      state.full_resync, state.dirty_upserts, state.dirty_removes = false, {}, {}
      local out = {}
      for oid, entry in pairs(state.entities) do out[#out + 1] = fmt_ent(oid, entry) end
      ent_res = (#out == 0) and 'FULL|' or ('FULL|' .. table.concat(out, ';'))
    elseif next(state.dirty_upserts) == nil and next(state.dirty_removes) == nil then
      ent_res = '__CLEAN__'
    else
      local up_out, rm_out = {}, {}
      for oid in pairs(state.dirty_upserts) do
        local e = state.entities[oid]
        if e then up_out[#up_out + 1] = fmt_ent(oid, e) end
      end
      for oid in pairs(state.dirty_removes) do rm_out[#rm_out + 1] = string.format('%.0f', oid) end
      state.dirty_upserts, state.dirty_removes = {}, {}
      ent_res = 'DELTA|' .. table.concat(up_out, ';') .. '|' .. table.concat(rm_out, ';')
    end
    return bacn_res .. '\n' .. ent_res
  end
  local function scan_coalition_once(coal)
    if not coalition or type(coalition.getGroups) ~= 'function' then return end
    local ok_g, groups = pcall(coalition.getGroups, coal)
    if not ok_g or type(groups) ~= 'table' then return end
    for i = 1, #groups do
      local ok_u, units = mcall(groups[i], 'getUnits')
      if ok_u and type(units) == 'table' then
        for j = 1, #units do sync_unit(units[j], false) end
      end
    end
  end
  local we = world and world.event
  local ev_birth, ev_dead = we and we.S_EVENT_BIRTH, we and we.S_EVENT_DEAD
  local ev_crash, ev_lost = we and we.S_EVENT_CRASH, we and we.S_EVENT_UNIT_LOST
  local ev_enter, ev_leave = we and we.S_EVENT_PLAYER_ENTER_UNIT, we and we.S_EVENT_PLAYER_LEAVE_UNIT
  local handler = {}
  function handler:onEvent(event)
    if type(event) ~= 'table' or not event.initiator or event.id == nil then return end
    local eid, init = event.id, event.initiator
    if (ev_birth ~= nil and eid == ev_birth) or (ev_leave ~= nil and eid == ev_leave) then
      local e_oid = sync_unit(init, true)
      if e_oid then state.pending_player_recheck[e_oid] = 2 end
    elseif ev_enter ~= nil and eid == ev_enter then
      sync_unit(init, true)
    elseif (ev_dead ~= nil and eid == ev_dead) or (ev_crash ~= nil and eid == ev_crash) or (ev_lost ~= nil and eid == ev_lost) then
      local raw_oid = get_object_id(init)
      if raw_oid then remove_entity(raw_oid) end
    end
  end
  scan_coalition_once(1)
  scan_coalition_once(2)
  if not world or type(world.addEventHandler) ~= 'function' then return '__NO_WORLD__' end
  world.addEventHandler(handler)
  state.handler = handler
  _G.__dcsDatalinkBridgeState = state
  return 'OK'
]=]
    return "do\n" .. string.gsub(body, "__TAG__", escape_lua_string(tag_token)) .. "\nend"
end

local POLL_ALL_SCRIPT = "local s = _G.__dcsDatalinkBridgeState; if type(s) ~= 'table' or type(s.poll) ~= 'function' then return '__MISSING__' end; return s.poll(false)"
local POLL_BACN_ONLY_SCRIPT = "local s = _G.__dcsDatalinkBridgeState; if type(s) ~= 'table' or type(s.poll) ~= 'function' then return '__MISSING__' end; s.dirty = true; return s.poll(true)"
local CLEANUP_MISSION_SCRIPT = "local p = _G.__dcsDatalinkBridgeState; if type(p) == 'table' and p.handler and world and world.removeEventHandler then pcall(world.removeEventHandler, p.handler) end; _G.__dcsDatalinkBridgeState = nil; return 'OK'"
local POLL_ALL_WRAPPED = wrap_sse_for_mission(POLL_ALL_SCRIPT, false)
local POLL_BACN_ONLY_WRAPPED = wrap_sse_for_mission(POLL_BACN_ONLY_SCRIPT, false)
local CLEANUP_MISSION_WRAPPED = wrap_sse_for_mission(CLEANUP_MISSION_SCRIPT, false)

local function parse_entities_csv(payload)
    local entities = {}
    if type(payload) ~= "string" or payload == "" then return entities end
    for entry in string.gmatch(payload, "[^;]+") do
        local id_s, coal_s, gid_s, air_s, awacs_s, plr_s, l16_s =
            string.match(entry, "^(%d+),(%d+),(%d+),(%d+),(%d+),(%d+),(%d+)$")
        if not id_s then
            id_s, coal_s, gid_s, air_s, awacs_s = string.match(entry, "^(%d+),(%d+),(%d+),(%d+),(%d+)$")
            plr_s, l16_s = "0", "0"
        end
        local id, coal, gid = tonumber(id_s), tonumber(coal_s), tonumber(gid_s)
        if id and id > 0 and (coal == 1 or coal == 2) then
            entities[#entities + 1] = {
                id = id, coalition = coal, group_id = (gid and gid > 0) and gid or id,
                is_air = (tonumber(air_s) == 1), is_awacs = (tonumber(awacs_s) == 1),
                is_player = (tonumber(plr_s) == 1), has_link16 = (tonumber(l16_s) == 1),
            }
        end
    end
    return entities
end

local function parse_bacn_csv(payload)
    local units = {}
    if type(payload) ~= "string" or payload == "" then return units end
    for entry in string.gmatch(payload, "[^;]+") do
        local id_s, x_s, y_s, z_s, coal_s =
            string.match(entry, "^(%d+),([%-%d%.eE%+]+),([%-%d%.eE%+]+),([%-%d%.eE%+]+),(%d+)$")
        local id, x, y, z, coal = tonumber(id_s), tonumber(x_s), tonumber(y_s), tonumber(z_s), tonumber(coal_s)
        if id and id > 0 and x and y and z and (coal == 1 or coal == 2) then
            units[#units + 1] = { id = id, x = x, y = y, z = z, coalition = coal }
        end
    end
    return units
end

local function parse_id_list_csv(payload)
    local ids = {}
    if type(payload) ~= "string" or payload == "" then return ids end
    for tok in string.gmatch(payload, "[^;]+") do
        local id = tonumber(tok)
        if id and id > 0 then ids[#ids + 1] = id end
    end
    return ids
end

local rt = {
    mission_active = false, is_server = false, handler_installed = false,
    hook_ok = false, hook_warned = false, sse_transport = nil,
    retry_pending = false, install_attempts = 0, last_install_t = -1.0,
    last_poll_t = -1.0, last_bacn_units = nil, last_bacn_sig = nil,
    needs_retry_sync = false, last_retry_t = -1.0, last_err_log_t = -1.0,
    last_cfg_t = -1.0, last_cfg_mtime = nil,
}

local function reset_mission_state()
    rt.mission_active, rt.hook_ok, rt.hook_warned, rt.sse_transport = false, false, false, nil
    rt.retry_pending, rt.install_attempts, rt.last_install_t, rt.last_poll_t = false, 0, -1.0, -1.0
    rt.last_bacn_units, rt.last_bacn_sig, rt.needs_retry_sync = nil, nil, false
    rt.last_retry_t, rt.last_err_log_t, rt.last_cfg_t = -1.0, -1.0, -1.0
end

local function get_real_time()
    if type(DCS) == "table" then
        for _, name in ipairs({ "getRealTime", "getModelTime" }) do
            if type(DCS[name]) == "function" then
                local ok, t = pcall(DCS[name])
                if ok and type(t) == "number" then return t end
            end
        end
    end
    return 0.0
end

local function load_user_config_override(force)
    if type(lfs) ~= "table" or type(lfs.writedir) ~= "function" then return false end
    local cfg_path = lfs.writedir() .. USER_CONFIG_RELATIVE_PATH
    local mtime = nil
    if type(lfs.attributes) == "function" then
        local ok_attr, attr = pcall(lfs.attributes, cfg_path, "modification")
        if ok_attr then mtime = attr end
    end
    if mtime == nil then
        if rt.last_cfg_mtime == nil then return false end
        rt.last_cfg_mtime, CONFIG = nil, clone_config(DEFAULT_CONFIG)
        log_info("User config removed; restored defaults")
        return true
    end
    if not force and rt.last_cfg_mtime == mtime then return false end
    local chunk, load_err = loadfile(cfg_path)
    rt.last_cfg_mtime = mtime
    if not chunk then
        log_warn("Failed to parse " .. cfg_path .. ": " .. tostring(load_err))
        return false
    end
    if type(setfenv) == "function" then setfenv(chunk, {}) end
    local ok, user_tbl = pcall(chunk)
    if not ok or type(user_tbl) ~= "table" then
        log_warn("Config override " .. cfg_path .. " did not return a table: " .. tostring(user_tbl))
        return false
    end
    local merged = clone_config(DEFAULT_CONFIG)
    for k, v in pairs(user_tbl) do
        local canonical = LEGACY_CONFIG_ALIASES[k] or k
        if LEGACY_CONFIG_ALIASES[k] and user_tbl[canonical] ~= nil then
            -- Canonical key takes precedence when both are present.
        elseif DEFAULT_CONFIG[canonical] == nil then
            log_warn("Config override unknown key ignored: '" .. tostring(k) .. "'")
        elseif type(v) ~= type(DEFAULT_CONFIG[canonical]) then
            log_warn("Config override type mismatch for '" .. tostring(k) .. "'")
        else
            merged[canonical] = v
        end
    end
    CONFIG = merged
    log_info("Loaded user config override from " .. cfg_path)
    return true
end

local function flush_bridge_logs()
    if type(DatalinkBridge.drain_logs) ~= "function" then return end
    local ok, lines = pcall(DatalinkBridge.drain_logs)
    if ok and type(lines) == "table" and type(net) == "table" and type(net.log) == "function" then
        for i = 1, #lines do net.log("[DatalinkBridge] " .. tostring(lines[i])) end
    end
end

local function call_bridge(fn_name, ...)
    local fn = DatalinkBridge[fn_name]
    if type(fn) ~= "function" then return false, nil end
    local ok, res = pcall(fn, ...)
    flush_bridge_logs()
    if not ok then log_warn(fn_name .. " error: " .. tostring(res)) end
    return ok, res
end

local function handle_mission_hook_unavailable(reason)
    rt.hook_ok, rt.retry_pending = false, false
    if rt.hook_warned then return end
    rt.hook_warned = true
    log_warn("Mission event hook unavailable (" .. tostring(reason) .. "); notifying bridge DLL")
    call_bridge("notify_mission_hook_unavailable")
end

local function sync_cached_bacn_units(now)
    if type(rt.last_bacn_units) ~= "table" then
        rt.needs_retry_sync = false
        return
    end
    local ok, unattached = call_bridge("sync_bacn_units", rt.last_bacn_units)
    if not ok then
        rt.needs_retry_sync, rt.last_retry_t = (#rt.last_bacn_units > 0), now
        return
    end
    local sig = tostring(#rt.last_bacn_units) .. ":" .. tostring(unattached)
    if sig ~= rt.last_bacn_sig then
        rt.last_bacn_sig = sig
        log_info(string.format("BACN sync: candidates=%d unattached=%s", #rt.last_bacn_units, tostring(unattached)))
    end
    rt.needs_retry_sync = (type(unattached) == "number" and unattached > 0 and #rt.last_bacn_units > 0)
    if rt.needs_retry_sync then rt.last_retry_t = now end
end

local function is_bridge_error_sentinel(s)
    return type(s) == "string" and (s == "__MISSING__" or s == "__ADO_NIL__" or s == "__NO_SSE_BRIDGE__"
        or string.sub(s, 1, 11) == "__ADO_ERR__" or string.sub(s, 1, 11) == "__SSE_ERR__"
        or string.sub(s, 1, 12) == "__LOAD_ERR__")
end

local function sse_exec(raw_script, wrapped_script)
    local is_scr = (rt.sse_transport == "scripting")
    return pcall(net.dostring_in, is_scr and "scripting" or "mission", is_scr and raw_script or wrapped_script)
end

local function apply_entity_payload(res)
    if not res or res == "__CLEAN__" or res == "__MISSING__" or is_bridge_error_sentinel(res) then return end
    if string.sub(res, 1, 5) == "FULL|" then
        local body = string.sub(res, 6)
        call_bridge("sync_mission_entities", body == "" and {} or parse_entities_csv(body))
        return
    end
    if string.sub(res, 1, 6) == "DELTA|" then
        local rest = string.sub(res, 7)
        local sep = string.find(rest, "|", 1, true)
        local upserts = parse_entities_csv(sep and string.sub(rest, 1, sep - 1) or rest)
        local removes = parse_id_list_csv(sep and string.sub(rest, sep + 1) or "")
        if #upserts == 0 and #removes == 0 then return end
        if type(DatalinkBridge.update_mission_entities) == "function" then
            call_bridge("update_mission_entities", upserts, removes)
        else
            call_bridge("sync_mission_entities", upserts)
        end
    end
end

local function poll_and_sync(now, bacn_only)
    if not rt.hook_ok then return end
    if type(net) ~= "table" or type(net.dostring_in) ~= "function" then
        handle_mission_hook_unavailable("net.dostring_in missing")
        return
    end
    local ok, res, status = sse_exec(
        bacn_only and POLL_BACN_ONLY_SCRIPT or POLL_ALL_SCRIPT,
        bacn_only and POLL_BACN_ONLY_WRAPPED or POLL_ALL_WRAPPED)
    if not ok or status == false or type(res) ~= "string" then
        handle_mission_hook_unavailable(tostring(res))
        return
    end
    if res == "__MISSING__" or is_bridge_error_sentinel(res) then
        handle_mission_hook_unavailable(res == "__MISSING__" and "mission state table missing" or res)
        return
    end
    local nl = string.find(res, "\n", 1, true)
    local bacn_res = nl and string.sub(res, 1, nl - 1) or res
    if bacn_res ~= "__CLEAN__" then
        rt.last_bacn_units = (bacn_res == "__EMPTY__") and {} or parse_bacn_csv(bacn_res)
        sync_cached_bacn_units(now)
    end
    if not bacn_only and nl then apply_entity_payload(string.sub(res, nl + 1)) end
end

local function mark_hook_installed(transport, via, now)
    rt.sse_transport, rt.handler_installed, rt.hook_ok, rt.retry_pending = transport, true, true, false
    log_info("Mission event hook installed via " .. via .. " (attempt " .. tostring(rt.install_attempts) .. ")")
    poll_and_sync(now, false)
end

local function install_mission_hook(now)
    rt.handler_installed, rt.install_attempts, rt.last_install_t = false, rt.install_attempts + 1, now
    if type(net) ~= "table" or type(net.dostring_in) ~= "function" then
        handle_mission_hook_unavailable("net.dostring_in missing")
        return
    end
    local install_script = build_install_script(CONFIG.tag_token)
    local ok_scr, res_scr, status_scr = pcall(net.dostring_in, "scripting", install_script)
    if ok_scr and status_scr ~= false and res_scr == "OK" then
        mark_hook_installed("scripting", "scripting", now)
        return
    end
    local ok, res, status = pcall(net.dostring_in, "mission", wrap_sse_for_mission(install_script, true))
    if ok and status ~= false and (res == "OK" or res == "OK|direct" or res == "OK|a_do_script") then
        local via = (res == "OK|a_do_script") and "mission/a_do_script" or ((res == "OK|direct") and "mission/direct" or "mission")
        mark_hook_installed("mission", via, now)
        return
    end
    local raw_reason = tostring(res)
    local transient = ok and status ~= false
        and (raw_reason == "__NO_WORLD__" or raw_reason == "__NO_SSE_BRIDGE__" or res_scr == "__NO_WORLD__")
    if transient and rt.install_attempts < MAX_INSTALL_ATTEMPTS then
        rt.retry_pending = true
        return
    end
    handle_mission_hook_unavailable("scripting=" .. tostring(res_scr) .. "; mission=" .. raw_reason)
end

local function is_due(last_t, now, interval) return last_t < 0.0 or now < last_t or (now - last_t) >= interval end
local callbacks = {}

function callbacks.onSimulationStart()
    rt.is_server = type(DCS) == "table" and type(DCS.isServer) == "function" and DCS.isServer() == true
    if not rt.is_server then return end
    reset_mission_state()
    load_user_config_override(true)
    call_bridge("configure", CONFIG)
    local is_mp = type(DCS) == "table" and type(DCS.isMultiplayer) == "function" and DCS.isMultiplayer() == true
    if not call_bridge("on_mission_start", is_mp) then return end
    rt.mission_active = true
    local now = get_real_time()
    install_mission_hook(now)
    rt.last_poll_t, rt.last_cfg_t = now, now
end

function callbacks.onSimulationFrame()
    if not rt.mission_active or not rt.is_server then return end
    local now = get_real_time()
    if is_due(rt.last_cfg_t, now, CONFIG_RELOAD_INTERVAL_SEC) then
        rt.last_cfg_t = now
        if load_user_config_override(false) then call_bridge("configure", CONFIG) end
    end
    if rt.retry_pending and not rt.hook_ok and not rt.hook_warned and is_due(rt.last_install_t, now, INSTALL_RETRY_INTERVAL_SEC) then
        install_mission_hook(now)
    end
    if rt.hook_ok and is_due(rt.last_poll_t, now, POLL_INTERVAL_SEC) then
        rt.last_poll_t = now
        poll_and_sync(now, false)
    end
    if rt.needs_retry_sync and rt.last_bacn_units and #rt.last_bacn_units > 0 and is_due(rt.last_retry_t, now, RETRY_SYNC_INTERVAL_SEC) then
        if rt.hook_ok and type(net) == "table" and type(net.dostring_in) == "function" then poll_and_sync(now, true)
        else sync_cached_bacn_units(now) end
    end
    local step_ok, step_err = pcall(DatalinkBridge.step)
    flush_bridge_logs()
    if not step_ok and is_due(rt.last_err_log_t, now, STEP_ERR_LOG_INTERVAL_SEC) then
        rt.last_err_log_t = now
        log_warn("step error: " .. tostring(step_err))
    end
end

function callbacks.onSimulationStop()
    if rt.handler_installed and type(net) == "table" and type(net.dostring_in) == "function" then
        sse_exec(CLEANUP_MISSION_SCRIPT, CLEANUP_MISSION_WRAPPED)
    end
    rt.handler_installed = false
    if rt.mission_active then call_bridge("on_mission_stop") end
    rt.is_server = false
    reset_mission_state()
end

if type(DCS) == "table" and type(DCS.setUserCallbacks) == "function" then
    DCS.setUserCallbacks(callbacks)
    log_info("Registered GameGUI callbacks (active on server/SP only)")
else
    log_warn("DCS.setUserCallbacks unavailable; callbacks not registered")
end
