-- DCS Datalink Bridge — Event-Driven GameGUI Hook (Lua 5.1)
-- Installed to: Saved Games/DCS/Scripts/Hooks/DatalinkBridge-hook.lua
-- Loads native DLL: Saved Games/DCS/Mods/tech/DCS_Datalink_Bridge/bin/DatalinkBridge.dll

local CONFIG = {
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
    max_tx_msgs_per_sec = 24,
    max_tx_burst_per_tick = 8,
    allow_human_relay = false,
    allow_unsafe_mp_fallback = false,
    mp_mail_fallback = "auto",
    mp_mail_los_check = false,
    log_j91_diagnostics = false,
    enable_test_hooks = false,
    j91_emits_mini_spi = false,
    lock_field_index = -1,
    lock_field_mask = 0,
}

-- Lua-side dirty-flag poll cadence (does NOT call coalition.getGroups after mission start).
local POLL_INTERVAL_SEC = 0.5
local RETRY_SYNC_INTERVAL_SEC = 2.0
local STEP_ERR_LOG_INTERVAL_SEC = 5.0
local INSTALL_RETRY_INTERVAL_SEC = 1.0
local MAX_INSTALL_ATTEMPTS = 6
local DLL_RELATIVE_PATH = "Mods\\tech\\DCS_Datalink_Bridge\\bin\\DatalinkBridge.dll"
local LOG_PREFIX = "[DatalinkBridge-hook] "

local function log_info(msg)
    if type(net) == "table" and type(net.log) == "function" then
        net.log(LOG_PREFIX .. tostring(msg))
    end
end

local function log_warn(msg)
    local text = LOG_PREFIX .. tostring(msg)
    if type(env) == "table" and type(env.warning) == "function" then
        pcall(env.warning, text)
    end
    if type(net) == "table" and type(net.log) == "function" then
        net.log("WARNING: " .. text)
    end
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

    log_info("Loaded " .. dll_path)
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

-- DCS 2.9 net.dostring_in("mission", ...) executes in the Mission Trigger/Action state,
-- where world/coalition are nil. Bridge into the Mission Scripting Environment (SSE) via
-- a_do_script() when available, while keeping direct execution when world is already present.
local function wrap_sse_for_mission(sse_code, direct_guard, include_via)
    local guard = direct_guard or "type(world) == 'table' and type(world.addEventHandler) == 'function'"
    local quoted = escape_lua_string(sse_code)
    local direct_via = include_via and "    if res == 'OK' then return 'OK|direct' end" or ""
    local ado_via = include_via and "    if res == 'OK' then return 'OK|a_do_script' end" or ""
    local lines = {
        "do",
        "  local code = " .. quoted,
        "  if " .. guard .. " then",
        "    local fn, err = loadstring(code, '@dcs_dl_sse')",
        "    if not fn then return '__LOAD_ERR__:' .. tostring(err) end",
        "    local ok, res = pcall(fn)",
        "    if not ok then return '__SSE_ERR__:' .. tostring(res) end",
    }
    if direct_via ~= "" then
        lines[#lines + 1] = direct_via
    end
    lines[#lines + 1] = "    if res == nil then return '' end"
    lines[#lines + 1] = "    return tostring(res)"
    lines[#lines + 1] = "  end"
    lines[#lines + 1] = "  if type(a_do_script) == 'function' then"
    lines[#lines + 1] = "    local ok, res = pcall(a_do_script, code)"
    lines[#lines + 1] = "    if not ok then return '__ADO_ERR__:' .. tostring(res) end"
    lines[#lines + 1] = "    if res == nil then return '__ADO_NIL__' end"
    if ado_via ~= "" then
        lines[#lines + 1] = ado_via
    end
    lines[#lines + 1] = "    return tostring(res)"
    lines[#lines + 1] = "  end"
    lines[#lines + 1] = "  return '__NO_SSE_BRIDGE__'"
    lines[#lines + 1] = "end"
    return table.concat(lines, "\n")
end

local function build_install_script(tag_token)
    local escaped_tag = escape_lua_string(tag_token)
    return table.concat({
        "do",
        "  local prev = _G.__dcsDatalinkBridgeState",
        "  if type(prev) == 'table' and prev.handler and world and world.removeEventHandler then",
        "    pcall(world.removeEventHandler, prev.handler)",
        "  end",
        "  local TAG = string.upper(" .. escaped_tag .. ")",
        "  if TAG == '' then TAG = 'BACN' end",
        "  local state = { units = {}, dirty = true, entities = {}, entities_dirty = true, handler = nil }",
        "  local AWACS_TYPES = { ['E-3A'] = true, ['E-2C'] = true, ['A-50'] = true, ['KJ-2000'] = true }",
        "  local L16_TYPES = { ['E-3A'] = true, ['E-2C'] = true, ['E-2D'] = true, ['F-16C_50'] = true, ['FA-18C_hornet'] = true }",
        "  local function matches_tag(name)",
        "    if type(name) ~= 'string' then return false end",
        "    return string.find(string.upper(name), TAG, 1, true) ~= nil",
        "  end",
        "  local function get_object_id(obj)",
        "    if type(obj) ~= 'table' and type(obj) ~= 'userdata' then return nil end",
        "    local ok_fn, fn = pcall(function() return obj.getObjectID end)",
        "    if ok_fn and type(fn) == 'function' then",
        "      local ok, oid = pcall(fn, obj)",
        "      if ok and type(oid) == 'number' and oid > 0 then return oid end",
        "    end",
        "    local ok, raw_id = pcall(function() return obj.id_ end)",
        "    if ok and type(raw_id) == 'number' and raw_id > 0 then return raw_id end",
        "    return nil",
        "  end",
        "  local function inspect_unit(u)",
        "    if not u then return nil end",
        "    local ok_ex, exists = pcall(function() return u:isExist() end)",
        "    if not ok_ex or not exists then return nil end",
        "    if Object and Object.Category and Object.Category.UNIT and u.getCategory then",
        "      local ok_cat, cat = pcall(function() return u:getCategory() end)",
        "      if not ok_cat or cat ~= Object.Category.UNIT then return nil end",
        "    end",
        "    if u.isActive then",
        "      local ok_act, active = pcall(function() return u:isActive() end)",
        "      if ok_act and active == false then return nil end",
        "    end",
        "    local ok_coal, coal = pcall(function() return u:getCoalition() end)",
        "    if not ok_coal or (coal ~= 1 and coal ~= 2) then return nil end",
        "    local ok_life, life = pcall(function() return u:getLife() end)",
        "    if not ok_life or type(life) ~= 'number' or life <= 0 then return nil end",
        "    local ok_plr, plr = pcall(function() return u:getPlayerName() end)",
        "    if not ok_plr or plr ~= nil then return nil end",
        "    local ok_uname, u_name = pcall(function() return u:getName() end)",
        "    local g_name = nil",
        "    local ok_grp, grp = pcall(function() return u:getGroup() end)",
        "    if ok_grp and grp then",
        "      local ok_gname, gn = pcall(function() return grp:getName() end)",
        "      if ok_gname then g_name = gn end",
        "    end",
        "    if not (matches_tag(ok_uname and u_name or nil) or matches_tag(g_name)) then",
        "      return nil",
        "    end",
        "    local oid = get_object_id(u)",
        "    if not oid then return nil end",
        "    local ok_pt, pt = pcall(function() return u:getPoint() end)",
        "    if not ok_pt or type(pt) ~= 'table' then return nil end",
        "    if type(pt.x) ~= 'number' or type(pt.y) ~= 'number' or type(pt.z) ~= 'number' then",
        "      return nil",
        "    end",
        "    return oid, u, coal",
        "  end",
        "  local function inspect_entity(u)",
        "    if not u then return nil end",
        "    local ok_ex, exists = pcall(function() return u:isExist() end)",
        "    if not ok_ex or not exists then return nil end",
        "    if Object and Object.Category and Object.Category.UNIT and u.getCategory then",
        "      local ok_cat, cat = pcall(function() return u:getCategory() end)",
        "      if not ok_cat or cat ~= Object.Category.UNIT then return nil end",
        "    end",
        "    if u.isActive then",
        "      local ok_act, active = pcall(function() return u:isActive() end)",
        "      if ok_act and active == false then return nil end",
        "    end",
        "    local ok_coal, coal = pcall(function() return u:getCoalition() end)",
        "    if not ok_coal or (coal ~= 1 and coal ~= 2) then return nil end",
        "    local ok_life, life = pcall(function() return u:getLife() end)",
        "    if not ok_life or type(life) ~= 'number' or life <= 0 then return nil end",
        "    local oid = get_object_id(u)",
        "    if not oid then return nil end",
        "    local grp_id = oid",
        "    local is_air = false",
        "    local ok_grp, grp = pcall(function() return u:getGroup() end)",
        "    if ok_grp and grp then",
        "      local ok_gid, gid = pcall(function() return grp:getID() end)",
        "      if ok_gid and type(gid) == 'number' and gid > 0 then grp_id = gid end",
        "      if Group and Group.Category and grp.getCategory then",
        "        local ok_gc, gcat = pcall(function() return grp:getCategory() end)",
        "        if ok_gc and (gcat == Group.Category.AIRPLANE or gcat == Group.Category.HELICOPTER) then",
        "          is_air = true",
        "        end",
        "      end",
        "    end",
        "    if not is_air and u.inAir then",
        "      local ok_air, in_air = pcall(function() return u:inAir() end)",
        "      if ok_air and in_air == true then is_air = true end",
        "    end",
        "    local is_awacs = false",
        "    if u.hasAttribute then",
        "      local ok_attr, has_awacs = pcall(function() return u:hasAttribute('AWACS') end)",
        "      if ok_attr and has_awacs == true then is_awacs = true end",
        "    end",
        "    local tname = nil",
        "    if u.getTypeName then",
        "      local ok_tn, tn = pcall(function() return u:getTypeName() end)",
        "      if ok_tn and type(tn) == 'string' then tname = tn end",
        "    end",
        "    if not is_awacs and tname and AWACS_TYPES[tname] == true then",
        "      is_awacs = true",
        "    end",
        "    local is_player = false",
        "    if u.getPlayerName then",
        "      local ok_plr, plr = pcall(function() return u:getPlayerName() end)",
        "      if ok_plr and type(plr) == 'string' and plr ~= '' then is_player = true end",
        "    end",
        "    local has_link16 = false",
        "    if u.hasAttribute then",
        "      local ok_l16, l16 = pcall(function() return u:hasAttribute('Link16') end)",
        "      if ok_l16 and l16 == true then has_link16 = true end",
        "    end",
        "    if not has_link16 and tname and L16_TYPES[tname] == true then",
        "      has_link16 = true",
        "    end",
        "    return oid, coal, grp_id, is_air, is_awacs, is_player, has_link16",
        "  end",
        "  local function scan_coalition_once(coal)",
        "    if not coalition or type(coalition.getGroups) ~= 'function' then return end",
        "    local ok_grps, groups = pcall(coalition.getGroups, coal)",
        "    if not ok_grps or type(groups) ~= 'table' then return end",
        "    for i = 1, #groups do",
        "      local grp = groups[i]",
        "      if grp and grp.getUnits then",
        "        local ok_units, units = pcall(function() return grp:getUnits() end)",
        "        if ok_units and type(units) == 'table' then",
        "          for j = 1, #units do",
        "            local u_obj = units[j]",
        "            local e_oid, e_coal, e_gid, e_air, e_awacs, e_plr, e_l16 = inspect_entity(u_obj)",
        "            if e_oid then",
        "              state.entities[e_oid] = { unit = u_obj, coalition = e_coal, group_id = e_gid, is_air = e_air, is_awacs = e_awacs, is_player = e_plr, has_link16 = e_l16 }",
        "            end",
        "            local oid, u, unit_coal = inspect_unit(u_obj)",
        "            if oid then",
        "              state.units[oid] = { unit = u, coalition = unit_coal }",
        "            end",
        "          end",
        "        end",
        "      end",
        "    end",
        "  end",
        "  local ev_birth = world and world.event and world.event.S_EVENT_BIRTH",
        "  local ev_dead = world and world.event and world.event.S_EVENT_DEAD",
        "  local ev_crash = world and world.event and world.event.S_EVENT_CRASH",
        "  local ev_lost = world and world.event and world.event.S_EVENT_UNIT_LOST",
        "  local ev_enter = world and world.event and world.event.S_EVENT_PLAYER_ENTER_UNIT",
        "  local handler = {}",
        "  function handler:onEvent(event)",
        "    if type(event) ~= 'table' or not event.initiator then return end",
        "    local eid = event.id",
        "    if eid == nil then return end",
        "    local init = event.initiator",
        "    if ev_birth ~= nil and eid == ev_birth then",
        "      local e_oid, e_coal, e_gid, e_air, e_awacs, e_plr, e_l16 = inspect_entity(init)",
        "      if e_oid then",
        "        state.entities[e_oid] = { unit = init, coalition = e_coal, group_id = e_gid, is_air = e_air, is_awacs = e_awacs, is_player = e_plr, has_link16 = e_l16 }",
        "        state.entities_dirty = true",
        "      end",
        "      local oid, u, unit_coal = inspect_unit(init)",
        "      if oid then",
        "        state.units[oid] = { unit = u, coalition = unit_coal }",
        "        state.dirty = true",
        "      else",
        "        local raw_oid = get_object_id(init)",
        "        if raw_oid and state.units[raw_oid] then",
        "          state.units[raw_oid] = nil",
        "          state.dirty = true",
        "        end",
        "      end",
        "    elseif ev_enter ~= nil and eid == ev_enter then",
        "      local e_oid, e_coal, e_gid, e_air, e_awacs, e_plr, e_l16 = inspect_entity(init)",
        "      if e_oid then",
        "        state.entities[e_oid] = { unit = init, coalition = e_coal, group_id = e_gid, is_air = e_air, is_awacs = e_awacs, is_player = e_plr, has_link16 = e_l16 }",
        "        state.entities_dirty = true",
        "      end",
        "      local raw_oid = get_object_id(init)",
        "      if raw_oid and state.units[raw_oid] then",
        "        state.units[raw_oid] = nil",
        "        state.dirty = true",
        "      end",
        "    elseif (ev_dead ~= nil and eid == ev_dead) or (ev_crash ~= nil and eid == ev_crash) or (ev_lost ~= nil and eid == ev_lost) then",
        "      local raw_oid = get_object_id(init)",
        "      if raw_oid then",
        "        if state.units[raw_oid] then",
        "          state.units[raw_oid] = nil",
        "          state.dirty = true",
        "        end",
        "        if state.entities[raw_oid] then",
        "          state.entities[raw_oid] = nil",
        "          state.entities_dirty = true",
        "        end",
        "      end",
        "    end",
        "  end",
        "  scan_coalition_once(1)",
        "  scan_coalition_once(2)",
        "  if world and type(world.addEventHandler) == 'function' then",
        "    world.addEventHandler(handler)",
        "    state.handler = handler",
        "  else",
        "    return '__NO_WORLD__'",
        "  end",
        "  _G.__dcsDatalinkBridgeState = state",
        "  return 'OK'",
        "end",
    }, "\n")
end

local POLL_MISSION_SCRIPT = table.concat({
    "do",
    "  local state = _G.__dcsDatalinkBridgeState",
    "  if type(state) ~= 'table' or type(state.units) ~= 'table' then",
    "    return '__MISSING__'",
    "  end",
    "  if not state.dirty then",
    "    return '__CLEAN__'",
    "  end",
    "  state.dirty = false",
    "  local out = {}",
    "  local stale = {}",
    "  for oid, entry in pairs(state.units) do",
    "    local u = entry and entry.unit",
    "    local coal = entry and entry.coalition",
    "    local keep = false",
    "    if u and (coal == 1 or coal == 2) then",
    "      local ok_ex, exists = pcall(function() return u:isExist() end)",
    "      local ok_life, life = pcall(function() return u:getLife() end)",
    "      local ok_plr, plr = pcall(function() return u:getPlayerName() end)",
    "      local ok_pt, pt = pcall(function() return u:getPoint() end)",
    "      if ok_ex and exists and ok_life and type(life) == 'number' and life > 0",
    "         and ok_plr and plr == nil and ok_pt and type(pt) == 'table'",
    "         and type(pt.x) == 'number' and type(pt.y) == 'number' and type(pt.z) == 'number' then",
    "        out[#out + 1] = string.format('%.0f,%.2f,%.2f,%.2f,%d', oid, pt.x, pt.y, pt.z, coal)",
    "        keep = true",
    "      end",
    "    end",
    "    if not keep then",
    "      stale[#stale + 1] = oid",
    "    end",
    "  end",
    "  for i = 1, #stale do",
    "    state.units[stale[i]] = nil",
    "  end",
    "  if #out == 0 then return '__EMPTY__' end",
    "  return table.concat(out, ';')",
    "end",
}, "\n")

local POLL_ENTITIES_SCRIPT = table.concat({
    "do",
    "  local state = _G.__dcsDatalinkBridgeState",
    "  if type(state) ~= 'table' or type(state.entities) ~= 'table' then",
    "    return '__MISSING__'",
    "  end",
    "  if not state.entities_dirty then",
    "    return '__CLEAN__'",
    "  end",
    "  state.entities_dirty = false",
    "  local out = {}",
    "  local stale = {}",
    "  for oid, entry in pairs(state.entities) do",
    "    local u = entry and entry.unit",
    "    local coal = entry and entry.coalition",
    "    local keep = false",
    "    if u and (coal == 1 or coal == 2) then",
    "      local ok_ex, exists = pcall(function() return u:isExist() end)",
    "      local ok_life, life = pcall(function() return u:getLife() end)",
    "      if ok_ex and exists and ok_life and type(life) == 'number' and life > 0 then",
    "        local gid = entry.group_id or oid",
    "        local is_air = entry.is_air and 1 or 0",
    "        local is_awacs = entry.is_awacs and 1 or 0",
    "        local is_player = entry.is_player and 1 or 0",
    "        if u.getPlayerName then",
    "          local ok_plr, plr = pcall(function() return u:getPlayerName() end)",
    "          if ok_plr then is_player = (type(plr) == 'string' and plr ~= '') and 1 or 0 end",
    "        end",
    "        local has_link16 = entry.has_link16 and 1 or 0",
    "        out[#out + 1] = string.format('%.0f,%d,%.0f,%d,%d,%d,%d', oid, coal, gid, is_air, is_awacs, is_player, has_link16)",
    "        keep = true",
    "      end",
    "    end",
    "    if not keep then",
    "      stale[#stale + 1] = oid",
    "    end",
    "  end",
    "  for i = 1, #stale do",
    "    state.entities[stale[i]] = nil",
    "  end",
    "  if #out == 0 then return '__EMPTY__' end",
    "  return table.concat(out, ';')",
    "end",
}, "\n")

local CLEANUP_MISSION_SCRIPT = table.concat({
    "do",
    "  local prev = _G.__dcsDatalinkBridgeState",
    "  if type(prev) == 'table' and prev.handler and world and world.removeEventHandler then",
    "    pcall(world.removeEventHandler, prev.handler)",
    "  end",
    "  _G.__dcsDatalinkBridgeState = nil",
    "  return 'OK'",
    "end",
}, "\n")

local POLL_MISSION_WRAPPED = wrap_sse_for_mission(POLL_MISSION_SCRIPT, nil, false)
local POLL_ENTITIES_WRAPPED = wrap_sse_for_mission(POLL_ENTITIES_SCRIPT, nil, false)
local CLEANUP_MISSION_WRAPPED = wrap_sse_for_mission(CLEANUP_MISSION_SCRIPT, nil, false)

local function parse_entities_csv(payload)
    local entities = {}
    if type(payload) ~= "string" or payload == "" then
        return entities
    end

    for entry in string.gmatch(payload, "[^;]+") do
        local id_s, coal_s, gid_s, air_s, awacs_s, plr_s, l16_s = string.match(
            entry,
            "^(%d+),(%d+),(%d+),(%d+),(%d+),(%d+),(%d+)$"
        )
        if not id_s then
            id_s, coal_s, gid_s, air_s, awacs_s = string.match(
                entry,
                "^(%d+),(%d+),(%d+),(%d+),(%d+)$"
            )
            plr_s = "0"
            l16_s = "0"
        end
        if id_s and coal_s and gid_s and air_s and awacs_s then
            local id = tonumber(id_s)
            local coal = tonumber(coal_s)
            local gid = tonumber(gid_s)
            local is_air = (tonumber(air_s) == 1)
            local is_awacs = (tonumber(awacs_s) == 1)
            local is_player = (tonumber(plr_s) == 1)
            local has_link16 = (tonumber(l16_s) == 1)
            if id and id > 0 and (coal == 1 or coal == 2) then
                entities[#entities + 1] = {
                    id = id,
                    coalition = coal,
                    group_id = (gid and gid > 0) and gid or id,
                    is_air = is_air,
                    is_awacs = is_awacs,
                    is_player = is_player,
                    has_link16 = has_link16,
                }
            end
        end
    end

    return entities
end

local function parse_bacn_csv(payload)
    local units = {}
    if type(payload) ~= "string" or payload == "" then
        return units
    end

    for entry in string.gmatch(payload, "[^;]+") do
        local id_s, x_s, y_s, z_s, coal_s = string.match(
            entry,
            "^(%d+),([%-%d%.eE%+]+),([%-%d%.eE%+]+),([%-%d%.eE%+]+),(%d+)$"
        )
        if id_s and x_s and y_s and z_s and coal_s then
            local id = tonumber(id_s)
            local x = tonumber(x_s)
            local y = tonumber(y_s)
            local z = tonumber(z_s)
            local coal = tonumber(coal_s)
            if id and id > 0 and x and y and z and (coal == 1 or coal == 2) then
                units[#units + 1] = {
                    id = id,
                    x = x,
                    y = y,
                    z = z,
                    coalition = coal,
                }
            end
        end
    end

    return units
end

local mission_active = false
local mission_handler_installed = false
local mission_hook_ok = false
local mission_hook_warned = false
local sse_transport = nil
local install_retry_pending = false
local install_attempts = 0
local last_install_attempt_time = -1.0
local last_install_reason = nil
local last_poll_time = -1.0
local last_bacn_units = nil
local needs_retry_sync = false
local last_retry_time = -1.0
local last_step_err_log_time = -1.0

local function is_active_server()
    return type(DCS) == "table" and type(DCS.isServer) == "function" and DCS.isServer() == true
end

local function is_multiplayer_session()
    return type(DCS) == "table" and type(DCS.isMultiplayer) == "function" and DCS.isMultiplayer() == true
end

local function get_model_time()
    if type(DCS) == "table" and type(DCS.getModelTime) == "function" then
        local ok, t = pcall(DCS.getModelTime)
        if ok and type(t) == "number" then
            return t
        end
    end
    return 0.0
end

local function flush_bridge_logs()
    if type(DatalinkBridge.drain_logs) ~= "function" then
        return
    end
    local ok, lines = pcall(DatalinkBridge.drain_logs)
    if not ok or type(lines) ~= "table" then
        return
    end
    if type(net) == "table" and type(net.log) == "function" then
        for i = 1, #lines do
            net.log("[DatalinkBridge] " .. tostring(lines[i]))
        end
    end
end

local function handle_mission_hook_unavailable(reason)
    mission_hook_ok = false
    install_retry_pending = false
    if not mission_hook_warned then
        mission_hook_warned = true
        log_warn("Mission event hook unavailable (" .. tostring(reason) .. "); notifying bridge DLL")
        if type(DatalinkBridge.notify_mission_hook_unavailable) == "function" then
            pcall(DatalinkBridge.notify_mission_hook_unavailable)
            flush_bridge_logs()
        end
    end
end

local function sync_cached_bacn_units(now)
    if type(last_bacn_units) ~= "table" then
        needs_retry_sync = false
        return
    end

    local sync_ok, unattached = pcall(DatalinkBridge.sync_bacn_units, last_bacn_units)
    flush_bridge_logs()
    if not sync_ok then
        log_warn("sync_bacn_units error: " .. tostring(unattached))
        needs_retry_sync = (#last_bacn_units > 0)
        last_retry_time = now
        return
    end

    if type(unattached) == "number" and unattached > 0 and #last_bacn_units > 0 then
        needs_retry_sync = true
        last_retry_time = now
    else
        needs_retry_sync = false
    end
end

local function is_bridge_error_sentinel(s)
    if type(s) ~= "string" then
        return false
    end
    return s == "__MISSING__"
        or s == "__ADO_NIL__"
        or s == "__NO_SSE_BRIDGE__"
        or string.sub(s, 1, 11) == "__ADO_ERR__"
        or string.sub(s, 1, 11) == "__SSE_ERR__"
        or string.sub(s, 1, 12) == "__LOAD_ERR__"
end

local function poll_and_sync_bacn_units(now)
    if not mission_hook_ok then
        return
    end
    if type(net) ~= "table" or type(net.dostring_in) ~= "function" then
        handle_mission_hook_unavailable("net.dostring_in missing")
        return
    end

    local state_name = (sse_transport == "scripting") and "scripting" or "mission"
    local script = (sse_transport == "scripting") and POLL_MISSION_SCRIPT or POLL_MISSION_WRAPPED
    local ok, res, status = pcall(net.dostring_in, state_name, script)
    if not ok or status == false or type(res) ~= "string" then
        handle_mission_hook_unavailable(tostring(res))
        return
    end
    if res == "__MISSING__" then
        handle_mission_hook_unavailable("mission state table missing")
        return
    end
    if is_bridge_error_sentinel(res) then
        handle_mission_hook_unavailable(res)
        return
    end
    if res == "__CLEAN__" then
        return
    end
    if res == "__EMPTY__" then
        last_bacn_units = {}
        sync_cached_bacn_units(now)
        return
    end

    last_bacn_units = parse_bacn_csv(res)
    sync_cached_bacn_units(now)
end

local function poll_and_sync_mission_entities()
    if not mission_hook_ok or type(DatalinkBridge.sync_mission_entities) ~= "function" then
        return
    end
    if type(net) ~= "table" or type(net.dostring_in) ~= "function" then
        return
    end

    local state_name = (sse_transport == "scripting") and "scripting" or "mission"
    local script = (sse_transport == "scripting") and POLL_ENTITIES_SCRIPT or POLL_ENTITIES_WRAPPED
    local ok, res, status = pcall(net.dostring_in, state_name, script)
    if not ok or status == false or type(res) ~= "string" then
        return
    end
    if res == "__CLEAN__" or res == "__MISSING__" or is_bridge_error_sentinel(res) then
        return
    end
    local entities = (res == "__EMPTY__") and {} or parse_entities_csv(res)
    local sync_ok, sync_err = pcall(DatalinkBridge.sync_mission_entities, entities)
    flush_bridge_logs()
    if not sync_ok then
        log_warn("sync_mission_entities error: " .. tostring(sync_err))
    end
end

local function install_mission_hook(now)
    mission_handler_installed = false
    install_attempts = install_attempts + 1
    last_install_attempt_time = now
    if type(net) ~= "table" or type(net.dostring_in) ~= "function" then
        install_retry_pending = false
        handle_mission_hook_unavailable("net.dostring_in missing")
        return
    end

    local install_script = build_install_script(CONFIG.tag_token)
    local wrapped_install = wrap_sse_for_mission(install_script, nil, true)
    local ok, res, status = pcall(net.dostring_in, "mission", wrapped_install)
    if ok and status ~= false and (res == "OK" or res == "OK|direct" or res == "OK|a_do_script") then
        sse_transport = "mission"
        mission_handler_installed = true
        mission_hook_ok = true
        install_retry_pending = false
        local via = "mission"
        if res == "OK|a_do_script" then
            via = "mission/a_do_script"
        elseif res == "OK|direct" then
            via = "mission/direct"
        end
        log_info("Mission event hook installed via " .. via .. " (attempt " .. tostring(install_attempts) .. ")")
        poll_and_sync_bacn_units(now)
        poll_and_sync_mission_entities()
        return
    end

    if not ok or status == false then
        install_retry_pending = false
        handle_mission_hook_unavailable(tostring(res))
        return
    end

    local raw_reason = tostring(res)
    local transient = (raw_reason == "__NO_WORLD__" or raw_reason == "__NO_SSE_BRIDGE__")
    local reason = raw_reason
    if raw_reason == "__NO_SSE_BRIDGE__" or raw_reason == "__ADO_NIL__" or raw_reason == "__NO_WORLD__" then
        local ok2, res2, status2 = pcall(net.dostring_in, "scripting", install_script)
        if ok2 and status2 ~= false and res2 == "OK" then
            sse_transport = "scripting"
            mission_handler_installed = true
            mission_hook_ok = true
            install_retry_pending = false
            log_info("Mission event hook installed via scripting (attempt " .. tostring(install_attempts) .. ")")
            poll_and_sync_bacn_units(now)
            poll_and_sync_mission_entities()
            return
        end
        reason = "mission=" .. raw_reason .. "; scripting=" .. tostring(res2)
    end

    if transient and install_attempts < MAX_INSTALL_ATTEMPTS then
        install_retry_pending = true
        last_install_reason = reason
        return
    end

    install_retry_pending = false
    handle_mission_hook_unavailable(reason)
end

local callbacks = {}

function callbacks.onSimulationStart()
    if not is_active_server() then
        return
    end

    mission_active = false
    mission_handler_installed = false
    mission_hook_ok = false
    mission_hook_warned = false
    sse_transport = nil
    install_retry_pending = false
    install_attempts = 0
    last_install_attempt_time = -1.0
    last_install_reason = nil
    last_poll_time = -1.0
    last_bacn_units = nil
    needs_retry_sync = false
    last_retry_time = -1.0
    last_step_err_log_time = -1.0

    local cfg_ok, cfg_err = pcall(DatalinkBridge.configure, CONFIG)
    flush_bridge_logs()
    if not cfg_ok then
        log_warn("configure error: " .. tostring(cfg_err))
    end

    local is_mp = is_multiplayer_session()
    local start_ok, start_err = pcall(DatalinkBridge.on_mission_start, is_mp)
    flush_bridge_logs()
    if not start_ok then
        log_warn("on_mission_start error: " .. tostring(start_err))
        return
    end

    mission_active = true
    local now = get_model_time()
    install_mission_hook(now)
    last_poll_time = now
end

function callbacks.onSimulationFrame()
    if not mission_active or not is_active_server() then
        return
    end

    local now = get_model_time()
    if install_retry_pending and not mission_hook_ok and not mission_hook_warned
       and (last_install_attempt_time < 0.0 or now < last_install_attempt_time
            or (now - last_install_attempt_time) >= INSTALL_RETRY_INTERVAL_SEC) then
        install_mission_hook(now)
    end

    if mission_hook_ok and (last_poll_time < 0.0 or now < last_poll_time or (now - last_poll_time) >= POLL_INTERVAL_SEC) then
        last_poll_time = now
        poll_and_sync_bacn_units(now)
        poll_and_sync_mission_entities()
    end

    if needs_retry_sync and last_bacn_units and #last_bacn_units > 0
       and (last_retry_time < 0.0 or now < last_retry_time or (now - last_retry_time) >= RETRY_SYNC_INTERVAL_SEC) then
        sync_cached_bacn_units(now)
    end

    local step_ok, step_err = pcall(DatalinkBridge.step)
    flush_bridge_logs()
    if not step_ok then
        if last_step_err_log_time < 0.0 or now < last_step_err_log_time or (now - last_step_err_log_time) >= STEP_ERR_LOG_INTERVAL_SEC then
            last_step_err_log_time = now
            log_warn("step error: " .. tostring(step_err))
        end
    end
end

function callbacks.onSimulationStop()
    if mission_handler_installed and type(net) == "table" and type(net.dostring_in) == "function" then
        local state_name = (sse_transport == "scripting") and "scripting" or "mission"
        local cleanup_script = (sse_transport == "scripting") and CLEANUP_MISSION_SCRIPT or CLEANUP_MISSION_WRAPPED
        pcall(net.dostring_in, state_name, cleanup_script)
    end
    mission_handler_installed = false

    if not mission_active then
        mission_hook_ok = false
        mission_hook_warned = false
        sse_transport = nil
        install_retry_pending = false
        install_attempts = 0
        last_install_attempt_time = -1.0
        last_install_reason = nil
        last_poll_time = -1.0
        last_bacn_units = nil
        needs_retry_sync = false
        last_retry_time = -1.0
        last_step_err_log_time = -1.0
        return
    end

    local stop_ok, stop_err = pcall(DatalinkBridge.on_mission_stop)
    flush_bridge_logs()
    if not stop_ok then
        log_warn("on_mission_stop error: " .. tostring(stop_err))
    end

    mission_active = false
    mission_hook_ok = false
    mission_hook_warned = false
    sse_transport = nil
    install_retry_pending = false
    install_attempts = 0
    last_install_attempt_time = -1.0
    last_install_reason = nil
    last_poll_time = -1.0
    last_bacn_units = nil
    needs_retry_sync = false
    last_retry_time = -1.0
    last_step_err_log_time = -1.0
end

if type(DCS) == "table" and type(DCS.setUserCallbacks) == "function" then
    DCS.setUserCallbacks(callbacks)
    log_info("Registered GameGUI callbacks (active on server/SP only)")
else
    log_warn("DCS.setUserCallbacks unavailable; callbacks not registered")
end
