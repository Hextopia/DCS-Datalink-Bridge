-- DCS Datalink Bridge — Event-Driven GameGUI Hook (Lua 5.1)
-- Installed: Saved Games/DCS/Scripts/Hooks/DatalinkBridge-hook.lua
-- DLL: Saved Games/DCS/Mods/tech/DCS_Datalink_Bridge/bin/DatalinkBridge.dll
local DEFAULT_CONFIG = {
    tag_token = "BACN", step_interval_sec = 0.25, track_expiry_sec = 30.0, mini_spi_expiry_sec = 6.0,
    heartbeat_cadence_sec = 5.0, ppli_cadence_sec = 1.5, air_contact_cadence_sec = 1.5,
    mini_spi_cadence_sec = 1.0, status_cadence_sec = 15.0, hostile_ground_cadence_sec = 2.0,
    friendly_ground_cadence_sec = 5.0, max_friendly_ground_groups = 16, max_air_tracks = 24,
    max_air_track_range_nm = 160.0, max_tx_msgs_per_sec = 48, max_tx_burst_per_tick = 16,
    allow_human_relay = false, allow_unsafe_mp_fallback = false, mp_mail_fallback = "auto",
    mp_mail_los_check = false, log_j91_diagnostics = false, enable_test_hooks = false,
    j91_emits_mini_spi = false, bridge_friendly_ground_to_l16 = false,
    lock_field_index = -1, lock_field_mask = 0, enable_bridge = true,
    enable_feature1_l16_ppli_to_sadl = true, enable_feature2_l16_tracks_to_sadl = true,
    enable_feature3_l16_target_sorting_to_sadl = true, enable_feature4_sadl_ppli_to_l16 = true,
    enable_feature5a_sadl_spi_to_l16 = true, enable_feature5a_hostile_ground_to_l16 = true,
    a10_spi_emit_j23_fallback = false, prevent_sadl_group_join = true,
    a10_spi_l16_sorting_env = 5, a10_spi_resolve_target_object = true,
    max_active_bacn_nodes_per_coalition = 4, dedup_mp_mail_across_nodes = true,
    coalition_max_tx_msgs_per_sec = 64, coalition_max_tx_burst_per_tick = 20,
    adaptive_load_shedding = true, prune_feature5b_player_threshold = 12,
    degrade_tier1_player_threshold = 16, degrade_tier2_player_threshold = 32,
    step_budget_warn_us = 750, step_budget_crit_us = 1500,
}
local function clone_config(src) local d = {}; for k, v in pairs(src) do d[k] = v end; return d end
local CONFIG = clone_config(DEFAULT_CONFIG)
local BRIDGE_VERSION = "v1.3.2"
local POLL_INTERVAL_SEC, RETRY_SYNC_INTERVAL_SEC = 0.5, 2.0
local STEP_ERR_LOG_INTERVAL_SEC, INSTALL_RETRY_INTERVAL_SEC = 5.0, 1.0
local CONFIG_RELOAD_INTERVAL_SEC, MAX_INSTALL_ATTEMPTS = 10.0, 6
local DLL_REL_PATH = "Mods\\tech\\DCS_Datalink_Bridge\\bin\\DatalinkBridge.dll"
local LOG_PREFIX = "[DatalinkBridge-hook] "
local WRITE_DIR = (type(lfs) == "table" and type(lfs.writedir) == "function") and lfs.writedir() or nil
local USER_CONFIG_PATH = WRITE_DIR and (WRITE_DIR .. "Config\\DatalinkBridge.lua") or nil
local function log_info(msg)
    if type(net) == "table" and type(net.log) == "function" then net.log(LOG_PREFIX .. tostring(msg)) end
end
local function log_warn(msg)
    local text = LOG_PREFIX .. tostring(msg)
    if type(env) == "table" and type(env.warning) == "function" then pcall(env.warning, text) end
    if type(net) == "table" and type(net.log) == "function" then net.log("WARNING: " .. text) end
end
local function load_bridge_module()
    if not WRITE_DIR then log_warn("lfs.writedir unavailable; bridge disabled"); return nil end
    local dll = WRITE_DIR .. DLL_REL_PATH
    local loader, err = package.loadlib(dll, "luaopen_DatalinkBridge")
    if not loader then log_warn("Failed to load " .. dll .. ": " .. tostring(err)); return nil end
    local ok, mod = pcall(loader)
    if not ok or type(mod) ~= "table" then
        log_warn("luaopen_DatalinkBridge failed: " .. tostring(mod)); return nil
    end
    local ver = type(mod.version) == "string" and mod.version or nil
    if ver and ver ~= BRIDGE_VERSION then
        log_warn("Version mismatch: Hook is " .. BRIDGE_VERSION .. " vs DLL " .. ver)
    end
    log_info("Loaded " .. dll .. " (" .. (ver or BRIDGE_VERSION) .. ")")
    return mod
end
local DatalinkBridge = load_bridge_module()
if not DatalinkBridge then return end
local drain_logs_fn = type(DatalinkBridge.drain_logs) == "function" and DatalinkBridge.drain_logs or nil
local function quote_lua_str(s) return string.format("%q", tostring(s or "")) end
-- Bridge into SSE via a_do_script() when running inside DCS 2.9's "mission" state.
local function wrap_sse_for_mission(sse_code, include_via)
    local d_via = include_via and "    if res == 'OK' then return 'OK|direct' end\n" or ""
    local a_via = include_via and "    if res == 'OK' then return 'OK|a_do_script' end\n" or ""
    return "do\n  local code = " .. quote_lua_str(sse_code) .. "\n"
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
        .. a_via .. "    return tostring(res)\n  end\n  return '__NO_SSE_BRIDGE__'\nend"
end
-- Precompiles polling closures on _G.__dcsDatalinkBridgeState to avoid 0.5s loadstring churn.
local function build_install_script(tag_token)
    local body = [=[
  if not world or type(world.addEventHandler) ~= 'function' then return '__NO_WORLD__' end
  local prev = _G.__dcsDatalinkBridgeState
  if type(prev) == 'table' and prev.handler and world.removeEventHandler then
    pcall(world.removeEventHandler, prev.handler)
  end
  local TAG = string.upper(__TAG__); if TAG == '' then TAG = 'BACN' end
  local state = { units = {}, dirty = true, entities = {}, dirty_upserts = {}, dirty_removes = {},
                  pending_player_recheck = {}, full_resync = true, sweep_key = nil, handler = nil }
  local AWACS_TYPES = { ['E-3A']=true, ['E-2C']=true, ['E-2D']=true, ['A-50']=true, ['KJ-2000']=true }
  local L16_TYPES = { ['E-3A']=true, ['E-2C']=true, ['E-2D']=true,
                      ['F-16C_50']=true, ['FA-18C_hornet']=true, ['JF-17']=true }
  local SADL_ONLY_PLAYER_TYPES = { ['A-10C'] = true, ['A-10C_2'] = true }
  local function matches_tag(name)
    return type(name) == 'string' and string.find(string.upper(name), TAG, 1, true) ~= nil
  end
  local function _mcall(o, k, arg)
    local fn = o[k]
    if type(fn) ~= 'function' then return '__NO_FN__' end
    if arg ~= nil then return fn(o, arg) end
    return fn(o)
  end
  local function mcall(o, k, arg)
    if not o then return false, nil end
    local ok, res = pcall(_mcall, o, k, arg)
    if not ok or res == '__NO_FN__' then return false, res end
    return true, res
  end
  local function mval(o, k, arg) local ok, v = mcall(o, k, arg); return ok and v or nil end
  local function player_state(u)
    local ok, plr = mcall(u, 'getPlayerName')
    if plr == '__NO_FN__' then ok, plr = true, nil end
    if not ok then return false, false, false end
    return true, (plr == nil), (type(plr) == 'string' and plr ~= '')
  end
  local function get_object_id(obj)
    if type(obj) ~= 'table' and type(obj) ~= 'userdata' then return nil end
    local oid = mval(obj, 'getObjectID')
    if type(oid) == 'number' and oid > 0 then return oid end
    local ok, raw = pcall(function() return obj.id_ end)
    return (ok and type(raw) == 'number' and raw > 0) and raw or nil
  end
  local function is_alive_unit(u)
    if not u or not mval(u, 'isExist') then return false end
    if Object and Object.Category and Object.Category.UNIT then
      local ok, cat = false, nil
      if type(Object.getCategory) == 'function' then ok, cat = pcall(Object.getCategory, u) end
      if not ok then ok, cat = mcall(u, 'getCategory') end
      if ok and cat ~= Object.Category.UNIT then return false end
    end
    if mval(u, 'isActive') == false then return false end
    local life = mval(u, 'getLife')
    return type(life) == 'number' and life > 0
  end
  local function sync_bacn_slot(oid, entry)
    if not oid then return end
    if entry and entry.is_bacn_tag and entry.no_player then
      local prev_e = state.units[oid]
      if not prev_e or prev_e.unit ~= entry.unit or prev_e.coalition ~= entry.coalition then
        state.dirty = true
      end
      state.units[oid] = entry
    elseif state.units[oid] then
      state.units[oid], state.dirty = nil, true
    end
  end
  local function remove_entity(raw_oid)
    if state.units[raw_oid] then state.units[raw_oid], state.dirty = nil, true end
    if state.entities[raw_oid] then
      state.entities[raw_oid], state.dirty_upserts[raw_oid] = nil, nil
      state.dirty_removes[raw_oid], state.pending_player_recheck[raw_oid] = true, nil
    end
  end
  local function sync_unit(u, mark_dirty)
    if not is_alive_unit(u) then return nil, nil end
    local coal = mval(u, 'getCoalition')
    if coal ~= 1 and coal ~= 2 then return nil, nil end
    local oid = get_object_id(u); if not oid then return nil, nil end
    local grp_id, is_air, g_name, grp = oid, false, nil, mval(u, 'getGroup')
    if grp then
      local gid = mval(grp, 'getID'); if type(gid) == 'number' and gid > 0 then grp_id = gid end
      g_name = mval(grp, 'getName')
      if Group and Group.Category then
        local gc = mval(grp, 'getCategory')
        is_air = (gc == Group.Category.AIRPLANE or gc == Group.Category.HELICOPTER)
      end
    end
    local u_name, tn = mval(u, 'getName'), mval(u, 'getTypeName')
    local tname = type(tn) == 'string' and tn or nil
    local is_awacs = (mval(u, 'hasAttribute', 'AWACS') == true) or (tname and AWACS_TYPES[tname]) or false
    local raw_l16 = (mval(u, 'hasAttribute', 'Link16') == true) or (tname and L16_TYPES[tname]) or false
    local _, no_player, is_player = player_state(u)
    local entry = {
      unit = u, coalition = coal, group_id = grp_id, is_air = is_air, is_awacs = is_awacs,
      is_player = is_player, no_player = no_player, raw_has_link16 = raw_l16, type_name = tname,
      has_link16 = raw_l16 and not (is_player and tname and SADL_ONLY_PLAYER_TYPES[tname]),
      is_bacn_tag = matches_tag(u_name) or matches_tag(g_name),
    }
    state.entities[oid] = entry
    if mark_dirty then state.dirty_upserts[oid], state.dirty_removes[oid] = true, nil end
    sync_bacn_slot(oid, entry)
    return oid, entry
  end
  local function refresh_entity(oid, entry)
    local u = entry and entry.unit
    if not is_alive_unit(u) then remove_entity(oid); return false end
    local ok_p, no_p, is_p = player_state(u)
    if ok_p then
      local l16 = entry.raw_has_link16 and not (is_p and SADL_ONLY_PLAYER_TYPES[entry.type_name])
      if is_p ~= entry.is_player or l16 ~= entry.has_link16 or no_p ~= entry.no_player then
        entry.is_player, entry.no_player, entry.has_link16 = is_p, no_p, l16
        state.dirty_upserts[oid] = true; sync_bacn_slot(oid, entry)
      end
    end
    return true
  end
  local function fmt_ent(oid, e)
    return string.format('%.0f,%d,%.0f,%d,%d,%d,%d', oid, e.coalition, e.group_id or oid,
      e.is_air and 1 or 0, e.is_awacs and 1 or 0, e.is_player and 1 or 0, e.has_link16 and 1 or 0)
  end
  local function collect_bacn()
    if not state.dirty then return '__CLEAN__' end
    state.dirty = false
    local out, stale = {}, {}
    for oid, e in pairs(state.units) do
      local u, c, keep = e and e.unit, e and e.coalition, false
      if u and (c == 1 or c == 2) and is_alive_unit(u) then
        local _, no_p = player_state(u); local pt = mval(u, 'getPoint')
        if no_p and type(pt) == 'table' and type(pt.x) == 'number'
           and type(pt.y) == 'number' and type(pt.z) == 'number' then
          out[#out + 1] = string.format('%.0f,%.2f,%.2f,%.2f,%d', oid, pt.x, pt.y, pt.z, c)
          keep = true
        end
      end
      if not keep then stale[#stale + 1] = oid end
    end
    for i = 1, #stale do remove_entity(stale[i]) end
    return (#out == 0) and '__EMPTY__' or table.concat(out, ';')
  end
  function state.poll(bacn_only)
    if bacn_only then state.dirty = true; return collect_bacn() end
    if next(state.pending_player_recheck) ~= nil then
      local done = {}
      for oid, rem in pairs(state.pending_player_recheck) do
        local e = state.entities[oid]
        if not e or not refresh_entity(oid, e) or rem <= 1 then done[#done + 1] = oid
        else state.pending_player_recheck[oid] = rem - 1 end
      end
      for i = 1, #done do state.pending_player_recheck[done[i]] = nil end
    end
    local k = state.sweep_key
    if k ~= nil and state.entities[k] == nil then k = nil end
    for _ = 1, 32 do
      local nk, e = next(state.entities, k)
      if nk == nil then k = nil; break end
      if refresh_entity(nk, e) then k = nk end
    end
    state.sweep_key = k
    local bacn_res, ent_res = collect_bacn(), nil
    if state.full_resync then
      state.full_resync, state.dirty_upserts, state.dirty_removes = false, {}, {}
      local out = {}
      for oid, e in pairs(state.entities) do out[#out + 1] = fmt_ent(oid, e) end
      ent_res = (#out == 0) and 'FULL|' or ('FULL|' .. table.concat(out, ';'))
    elseif next(state.dirty_upserts) == nil and next(state.dirty_removes) == nil then
      ent_res = '__CLEAN__'
    else
      local up, rm = {}, {}
      for oid in pairs(state.dirty_upserts) do
        local e = state.entities[oid]; if e then up[#up + 1] = fmt_ent(oid, e) end
      end
      for oid in pairs(state.dirty_removes) do rm[#rm + 1] = string.format('%.0f', oid) end
      state.dirty_upserts, state.dirty_removes = {}, {}
      ent_res = 'DELTA|' .. table.concat(up, ';') .. '|' .. table.concat(rm, ';')
    end
    return bacn_res .. '\n' .. ent_res
  end
  local function scan_coalition(coal)
    if not coalition or type(coalition.getGroups) ~= 'function' then return end
    local ok, groups = pcall(coalition.getGroups, coal)
    if not ok or type(groups) ~= 'table' then return end
    for i = 1, #groups do
      local units = mval(groups[i], 'getUnits')
      if type(units) == 'table' then for j = 1, #units do sync_unit(units[j], false) end end
    end
  end
  local we, handler = world.event, {}
  function handler:onEvent(ev)
    if type(ev) ~= 'table' or not ev.initiator or ev.id == nil or not we then return end
    local eid, init = ev.id, ev.initiator
    if eid == we.S_EVENT_BIRTH or eid == we.S_EVENT_PLAYER_LEAVE_UNIT then
      local oid = sync_unit(init, true); if oid then state.pending_player_recheck[oid] = 2 end
    elseif eid == we.S_EVENT_PLAYER_ENTER_UNIT then
      sync_unit(init, true)
    elseif eid == we.S_EVENT_DEAD or eid == we.S_EVENT_CRASH or eid == we.S_EVENT_UNIT_LOST then
      local oid = get_object_id(init); if oid then remove_entity(oid) end
    end
  end
  scan_coalition(1); scan_coalition(2)
  world.addEventHandler(handler); state.handler = handler
  _G.__dcsDatalinkBridgeState = state
  return 'OK'
]=]
    return "do\n" .. string.gsub(body, "__TAG__", quote_lua_str(tag_token)) .. "\nend"
end
local POLL_SCRIPTS, POLL_WRAPPED = {}, {}
for _, b in ipairs({ false, true }) do
    local s = "local s=_G.__dcsDatalinkBridgeState; if type(s)~='table' or not s.poll then "
        .. "return '__MISSING__' end; return s.poll(" .. tostring(b) .. ")"
    POLL_SCRIPTS[b], POLL_WRAPPED[b] = s, wrap_sse_for_mission(s, false)
end
local CLEANUP_SCRIPT = "local p=_G.__dcsDatalinkBridgeState; if type(p)=='table' and p.handler "
    .. "and world and world.removeEventHandler then pcall(world.removeEventHandler,p.handler) end; "
    .. "_G.__dcsDatalinkBridgeState=nil; return 'OK'"
local CLEANUP_WRAPPED = wrap_sse_for_mission(CLEANUP_SCRIPT, false)
local function parse_entities_csv(payload)
    local out = {}; if type(payload) ~= "string" or payload == "" then return out end
    for id_s, c_s, g_s, a_s, w_s, p_s, l_s in
        string.gmatch(payload, "(%d+),(%d+),(%d+),(%d+),(%d+),(%d+),(%d+)") do
        local id, coal, gid = tonumber(id_s), tonumber(c_s), tonumber(g_s)
        if id > 0 and (coal == 1 or coal == 2) then
            out[#out + 1] = { id = id, coalition = coal, group_id = gid > 0 and gid or id,
                is_air = a_s == "1", is_awacs = w_s == "1", is_player = p_s == "1", has_link16 = l_s == "1" }
        end
    end
    return out
end
local function parse_bacn_csv(payload)
    local out = {}; if type(payload) ~= "string" or payload == "" then return out end
    for id_s, xs, ys, zs, cs in
        string.gmatch(payload, "(%d+),([%-%d%.eE%+]+),([%-%d%.eE%+]+),([%-%d%.eE%+]+),(%d+)") do
        local id, x, y, z, c = tonumber(id_s), tonumber(xs), tonumber(ys), tonumber(zs), tonumber(cs)
        if id > 0 and x and y and z and (c == 1 or c == 2) then
            out[#out + 1] = { id = id, x = x, y = y, z = z, coalition = c }
        end
    end
    return out
end
local function parse_id_list_csv(payload)
    local out = {}; if type(payload) ~= "string" or payload == "" then return out end
    for tok in string.gmatch(payload, "%d+") do local id = tonumber(tok); if id > 0 then out[#out + 1] = id end end
    return out
end
local rt = { is_server = false, last_cfg_mtime = nil }
local function reset_mission_state()
    rt.mission_active, rt.hook_ok, rt.hook_warned, rt.sse_transport = false, false, false, nil
    rt.handler_installed, rt.retry_pending, rt.install_attempts = false, false, 0
    rt.last_install_t, rt.last_poll_t, rt.last_retry_t, rt.last_err_log_t, rt.last_cfg_t = -1, -1, -1, -1, -1
    rt.last_bacn_units, rt.last_bacn_sig, rt.needs_retry_sync = nil, nil, false
end
reset_mission_state()
local function get_real_time()
    if type(DCS) == "table" then
        for _, fn in ipairs({ "getRealTime", "getModelTime" }) do
            if type(DCS[fn]) == "function" then
                local ok, t = pcall(DCS[fn]); if ok and type(t) == "number" then return t end
            end
        end
    end
    return 0.0
end
local function load_user_config_override(force)
    if not USER_CONFIG_PATH then return false end
    local mtime = nil
    if type(lfs.attributes) == "function" then
        local ok_a, attr = pcall(lfs.attributes, USER_CONFIG_PATH, "modification")
        if ok_a then mtime = attr end
    end
    if mtime == nil then
        if rt.last_cfg_mtime == nil then return false end
        rt.last_cfg_mtime, CONFIG = nil, clone_config(DEFAULT_CONFIG)
        log_info("User config removed; restored defaults"); return true
    end
    if not force and rt.last_cfg_mtime == mtime then return false end
    local chunk, err = loadfile(USER_CONFIG_PATH); rt.last_cfg_mtime = mtime
    if not chunk then log_warn("Failed to parse " .. USER_CONFIG_PATH .. ": " .. tostring(err)); return false end
    if type(setfenv) == "function" then setfenv(chunk, {}) end
    local ok, user_tbl = pcall(chunk)
    if not ok or type(user_tbl) ~= "table" then
        log_warn("Config override did not return a table: " .. tostring(user_tbl)); return false
    end
    local merged = clone_config(DEFAULT_CONFIG)
    for k, v in pairs(user_tbl) do
        local ck = (type(k) == "string" and k:find("_flow", 1, true)) and k:gsub("_flow", "_feature", 1) or k
        if ck ~= k and user_tbl[ck] ~= nil then
        elseif DEFAULT_CONFIG[ck] == nil then
            log_warn("Config override unknown key ignored: '" .. tostring(k) .. "'")
        else
            local exp, got = type(DEFAULT_CONFIG[ck]), type(v)
            local ok_t = (got == exp) or (ck == "mp_mail_fallback" and got == "boolean")
            if not ok_t or (got == "number" and v ~= v) then
                log_warn("Config override invalid value for '" .. tostring(k) .. "'")
            else merged[ck] = v end
        end
    end
    CONFIG = merged; log_info("Loaded user config override from " .. USER_CONFIG_PATH); return true
end
local function flush_bridge_logs()
    if not drain_logs_fn then return end
    local ok, lines = pcall(drain_logs_fn)
    if ok and type(lines) == "table" and type(net) == "table" and type(net.log) == "function" then
        for i = 1, #lines do net.log("[DatalinkBridge] " .. tostring(lines[i])) end
    end
end
local function call_bridge(fn_name, ...)
    local fn = DatalinkBridge[fn_name]; if type(fn) ~= "function" then return false, nil end
    local ok, res = pcall(fn, ...); flush_bridge_logs()
    if not ok then log_warn(fn_name .. " error: " .. tostring(res)) end
    return ok, res
end
local function handle_hook_unavail(reason)
    rt.hook_ok, rt.retry_pending = false, false; if rt.hook_warned then return end
    rt.hook_warned = true
    log_warn("Mission event hook unavailable (" .. tostring(reason) .. "); notifying bridge DLL")
    call_bridge("notify_mission_hook_unavailable")
end
local function sync_cached_bacn_units(now)
    if type(rt.last_bacn_units) ~= "table" then rt.needs_retry_sync = false; return end
    local ok, unatt = call_bridge("sync_bacn_units", rt.last_bacn_units)
    if not ok then rt.needs_retry_sync, rt.last_retry_t = (#rt.last_bacn_units > 0), now; return end
    local sig = tostring(#rt.last_bacn_units) .. ":" .. tostring(unatt)
    if sig ~= rt.last_bacn_sig then
        rt.last_bacn_sig = sig
        log_info(string.format("BACN sync: candidates=%d unattached=%s", #rt.last_bacn_units, tostring(unatt)))
    end
    rt.needs_retry_sync = (type(unatt) == "number" and unatt > 0 and #rt.last_bacn_units > 0)
    if rt.needs_retry_sync then rt.last_retry_t = now end
end
local function is_err_sentinel(s)
    return type(s) == "string" and (s == "__MISSING__" or s == "__ADO_NIL__" or s == "__NO_SSE_BRIDGE__"
        or string.sub(s, 1, 11) == "__ADO_ERR__" or string.sub(s, 1, 11) == "__SSE_ERR__"
        or string.sub(s, 1, 12) == "__LOAD_ERR__")
end
local function sse_exec(raw, wrapped)
    if rt.sse_transport == "scripting" then return pcall(net.dostring_in, "scripting", raw) end
    return pcall(net.dostring_in, "mission", wrapped)
end
local function apply_entity_payload(res)
    if not res or res == "__CLEAN__" or is_err_sentinel(res) then return end
    if string.sub(res, 1, 5) == "FULL|" then
        local b = string.sub(res, 6)
        call_bridge("sync_mission_entities", b == "" and {} or parse_entities_csv(b))
    elseif string.sub(res, 1, 6) == "DELTA|" then
        local rest, sep = string.sub(res, 7), string.find(string.sub(res, 7), "|", 1, true)
        local up = parse_entities_csv(sep and string.sub(rest, 1, sep - 1) or rest)
        local rm = parse_id_list_csv(sep and string.sub(rest, sep + 1) or "")
        if #up > 0 or #rm > 0 then call_bridge("update_mission_entities", up, rm) end
    end
end
local function poll_and_sync(now, bacn_only)
    if not rt.hook_ok then return end
    if type(net) ~= "table" or type(net.dostring_in) ~= "function" then
        handle_hook_unavail("net.dostring_in missing"); return
    end
    local ok, res, st = sse_exec(POLL_SCRIPTS[bacn_only], POLL_WRAPPED[bacn_only])
    if not ok or st == false or type(res) ~= "string" then handle_hook_unavail(tostring(res)); return end
    if is_err_sentinel(res) then
        handle_hook_unavail(res == "__MISSING__" and "mission state missing" or res); return
    end
    local nl = string.find(res, "\n", 1, true)
    local bacn_res = nl and string.sub(res, 1, nl - 1) or res
    if bacn_res ~= "__CLEAN__" then
        rt.last_bacn_units = (bacn_res == "__EMPTY__") and {} or parse_bacn_csv(bacn_res)
        sync_cached_bacn_units(now)
    end
    if not bacn_only and nl then apply_entity_payload(string.sub(res, nl + 1)) end
end
local function mark_installed(transport, via, now)
    rt.sse_transport, rt.handler_installed, rt.hook_ok, rt.retry_pending = transport, true, true, false
    log_info("Mission event hook installed via " .. via .. " (attempt " .. rt.install_attempts .. ")")
    poll_and_sync(now, false)
end
local function install_mission_hook(now)
    rt.handler_installed, rt.install_attempts, rt.last_install_t = false, rt.install_attempts + 1, now
    if type(net) ~= "table" or type(net.dostring_in) ~= "function" then
        handle_hook_unavail("net.dostring_in missing"); return
    end
    local script = build_install_script(CONFIG.tag_token)
    local ok_s, res_s, st_s = pcall(net.dostring_in, "scripting", script)
    if ok_s and st_s ~= false and res_s == "OK" then mark_installed("scripting", "scripting", now); return end
    local ok, res, st = pcall(net.dostring_in, "mission", wrap_sse_for_mission(script, true))
    if ok and st ~= false and (res == "OK" or res == "OK|direct" or res == "OK|a_do_script") then
        local via = res == "OK|a_do_script" and "mission/a_do_script"
            or (res == "OK|direct" and "mission/direct" or "mission")
        mark_installed("mission", via, now); return
    end
    local raw = tostring(res)
    local tr = ok and st ~= false and (raw == "__NO_WORLD__" or raw == "__NO_SSE_BRIDGE__" or res_s == "__NO_WORLD__")
    if tr and rt.install_attempts < MAX_INSTALL_ATTEMPTS then rt.retry_pending = true; return end
    handle_hook_unavail("scripting=" .. tostring(res_s) .. "; mission=" .. raw)
end
local function is_due(last_t, now, interval) return last_t < 0 or now < last_t or (now - last_t) >= interval end
local callbacks = {}
function callbacks.onSimulationStart()
    rt.is_server = type(DCS) == "table" and type(DCS.isServer) == "function" and DCS.isServer() == true
    if not rt.is_server then return end
    reset_mission_state(); load_user_config_override(true); call_bridge("configure", CONFIG)
    local mp = type(DCS) == "table" and type(DCS.isMultiplayer) == "function" and DCS.isMultiplayer() == true
    if not call_bridge("on_mission_start", mp) then return end
    rt.mission_active = true; local now = get_real_time()
    install_mission_hook(now); rt.last_poll_t, rt.last_cfg_t = now, now
end
function callbacks.onSimulationFrame()
    if not rt.mission_active or not rt.is_server then return end
    local now = get_real_time()
    if is_due(rt.last_cfg_t, now, CONFIG_RELOAD_INTERVAL_SEC) then
        rt.last_cfg_t = now; local prev_tag = CONFIG.tag_token
        if load_user_config_override(false) then
            call_bridge("configure", CONFIG)
            if CONFIG.tag_token ~= prev_tag and (rt.hook_ok or rt.retry_pending) then
                rt.install_attempts, rt.hook_warned = 0, false; install_mission_hook(now)
            end
        end
    end
    if rt.retry_pending and not rt.hook_ok and not rt.hook_warned
       and is_due(rt.last_install_t, now, INSTALL_RETRY_INTERVAL_SEC) then install_mission_hook(now) end
    if rt.hook_ok and is_due(rt.last_poll_t, now, POLL_INTERVAL_SEC) then
        rt.last_poll_t = now; poll_and_sync(now, false)
    end
    if rt.needs_retry_sync and rt.last_bacn_units and #rt.last_bacn_units > 0
       and is_due(rt.last_retry_t, now, RETRY_SYNC_INTERVAL_SEC) then
        rt.last_retry_t = now
        if rt.hook_ok and type(net) == "table" and type(net.dostring_in) == "function" then
            poll_and_sync(now, true)
        else sync_cached_bacn_units(now) end
    end
    local ok, err = pcall(DatalinkBridge.step); flush_bridge_logs()
    if not ok and is_due(rt.last_err_log_t, now, STEP_ERR_LOG_INTERVAL_SEC) then
        rt.last_err_log_t = now; log_warn("step error: " .. tostring(err))
    end
end
function callbacks.onSimulationStop()
    if rt.handler_installed and type(net) == "table" and type(net.dostring_in) == "function" then
        sse_exec(CLEANUP_SCRIPT, CLEANUP_WRAPPED)
    end
    rt.handler_installed = false
    if rt.mission_active then call_bridge("on_mission_stop") end
    rt.is_server = false; reset_mission_state()
end
if type(DCS) == "table" and type(DCS.setUserCallbacks) == "function" then
    DCS.setUserCallbacks(callbacks)
    log_info("Registered GameGUI callbacks (active on server/SP only)")
else
    log_warn("DCS.setUserCallbacks unavailable; callbacks not registered")
end
