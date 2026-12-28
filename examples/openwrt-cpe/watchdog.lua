#!/usr/bin/env lua
-- SIM Switcher 4X 宿主 watchdog（参考实现）
--
-- 每 30 秒探活一次；连续断网计时用 /proc/uptime 单调时钟（同 simctl.lua
-- 的 monotonic_s），顺序：先射频复位（rf-reset），仍断网且达到
-- failover_after_s 才按「每日上限 + 槽位冷却 + populated」自动切卡。
-- 另监控板子 /status 的 boot_id：跳变 + 非 SIM1 + 链路异常时，先补一次
-- 射频复位重认卡（复位瞬切 SIM1 毛刺的自愈，见 AGENTS.md §3.2）。
--
-- 用法:
--   lua watchdog.lua            -- 常驻循环
--   lua watchdog.lua --once     -- 只跑一轮（调试/被外部调度时用）
--
-- 状态文件都放在 config.json 的 state_dir（默认 tmpfs，不落盘磨损）:
--   watchdog-state.json  断网起始单调时刻、上次 boot_id、射频复位时间等
--   failover-log.jsonl   每次自动切卡/回滚一行 JSON（仅本地参考）

local wd_dir = (arg and arg[0] or ""):match("^(.*)/[^/]*$") or "."
package.path = package.path .. ";" .. wd_dir .. "/?.lua"
local simctl = require("simctl")

local INTERVAL_S = 30
local DOWN_WARN_S = 300          -- 断网 5 分钟仅告警，不动手
local FAILOVER_AFTER_S = 1800    -- 断网 30 分钟且射频复位无效后才故障转移
local DAILY_LIMIT = 2            -- 同自然日自动切卡上限
local COOLDOWN_S = 3600          -- 被回滚/切入失败的槽位冷却 60 分钟

local STATE_DIR = "/tmp/sim-switcher"
local STATE_FILE = STATE_DIR .. "/watchdog-state.json"
local LOG_FILE = STATE_DIR .. "/failover-log.jsonl"
local PAUSE_FILE = STATE_DIR .. "/maintenance_pause"  -- 人工 activate 时写入

local function read_file(path)
  local fh = io.open(path, "r")
  if not fh then return nil end
  local data = fh:read("*a")
  fh:close()
  return data
end

local function write_file(path, text)
  os.execute("mkdir -p '" .. STATE_DIR .. "'")
  local fh = io.open(path, "w")
  if fh then fh:write(text) fh:close() end
end

local function append_log(line)
  local fh = io.open(LOG_FILE, "a")
  if fh then fh:write(line .. "\n") fh:close() end
end

local function json_num(text, key)
  local v = text and text:match('"' .. key .. '"%s*:%s*(-?%d+)')
  return v and tonumber(v) or nil
end
local function json_str(text, key)
  return text and text:match('"' .. key .. '"%s*:%s*"([^"]*)"')
end

local function sleep(sec)
  os.execute("sleep " .. tostring(sec))
end

local function today_key()
  return os.date("!%Y-%m-%d")  -- UTC 日期键；按自然日限流足够（时区差异只差边界几小时）
end

-- ---------------------------------------------------------------------------
-- 状态（全部是最小字段；正式部署可换 cjson 结构化读写）
-- ---------------------------------------------------------------------------
local function load_state()
  local raw = read_file(STATE_FILE)
  return {
    down_since = json_num(raw, "down_since"),
    last_rf_reset_at = json_num(raw, "last_rf_reset_at"),
    last_boot_id = json_num(raw, "last_boot_id"),
    failover_day = json_str(raw, "failover_day"),
    failover_count = json_num(raw, "failover_count") or 0,
    cooldown_until = json_num(raw, "cooldown_until") or 0,
  }
end

local function save_state(s)
  write_file(STATE_FILE, string.format(
    '{"down_since":%s,"last_rf_reset_at":%s,"last_boot_id":%s,' ..
    '"failover_day":"%s","failover_count":%d,"cooldown_until":%d}\n',
    s.down_since and tostring(s.down_since) or "null",
    s.last_rf_reset_at and tostring(s.last_rf_reset_at) or "null",
    s.last_boot_id and tostring(s.last_boot_id) or "null",
    s.failover_day or "", s.failover_count or 0, s.cooldown_until or 0))
end

local function next_failover_slot(status, state)
  -- 按固定顺序找下一个不同于当前、且未冷却的槽位；是否真的已插卡以
  -- 板子 /status 的 populated 为准。真实流量/余量策略不在此文件里写死：
  -- 参考实现只做「连通性故障转移」，主动换卡请走 simctl safe/activate。
  local populated = {}
  local raw = status.raw or ""
  local list = raw:match('"populated"%s*:%s*%[([^%]]*)%]') or ""
  for n in list:gmatch("%d+") do populated[tonumber(n)] = true end
  for slot = 1, 4 do
    if slot ~= status.slot and populated[slot]
        and simctl.monotonic_s() >= (state.cooldown_until or 0) then
      return slot
    end
  end
  return nil
end

local function paused()
  return read_file(PAUSE_FILE) ~= nil
end

-- ---------------------------------------------------------------------------
-- 一轮逻辑
-- ---------------------------------------------------------------------------
local function tick_once(state)
  local now = simctl.monotonic_s()
  local status = simctl.board_status()
  local online = simctl.probe_wan()

  -- boot_id 跳变自愈：非 SIM1 槽位、板子重启过且链路异常，先射频复位
  if status and status.boot_id and state.last_boot_id
      and status.boot_id ~= state.last_boot_id then
    state.last_boot_id = status.boot_id
    if status.slot and status.slot ~= 1 and not online then
      io.stderr:write("[watchdog] boot_id 跳变且链路异常，补射频复位\n")
      simctl.modem_rf_off(); sleep(3); simctl.modem_rf_on()
      sleep(15)
      online = simctl.probe_wan()
      state.last_rf_reset_at = simctl.monotonic_s()
      append_log('{"event":"boot_id_rf_reset","boot_id":' .. status.boot_id .. "}")
    end
  elseif status and status.boot_id then
    state.last_boot_id = status.boot_id
  end

  if online then
    if state.down_since then
      append_log('{"event":"recovered","down_s":' ..
        (simctl.monotonic_s() - state.down_since) .. "}")
    end
    state.down_since = nil
    state.last_rf_reset_at = nil
    save_state(state)
    return state
  end

  if not state.down_since then state.down_since = now end
  local down_s = now - state.down_since

  if down_s >= DOWN_WARN_S and not state.last_rf_reset_at then
    io.stderr:write("[watchdog] 断网 " .. down_s .. "s，先射频复位\n")
    simctl.modem_rf_off(); sleep(3); simctl.modem_rf_on()
    state.last_rf_reset_at = simctl.monotonic_s()
    append_log('{"event":"rf_reset","down_s":' .. down_s .. "}")
  end

  if down_s < FAILOVER_AFTER_S or paused() then
    save_state(state)
    return state
  end

  -- 断网已久且射频复位无效：检查限流后尝试自动故障转移
  local day = today_key()
  if state.failover_day ~= day then
    state.failover_day = day
    state.failover_count = 0
  end
  if state.failover_count >= DAILY_LIMIT then
    io.stderr:write("[watchdog] 今日自动切卡已达上限，停止再切\n")
    save_state(state)
    return state
  end
  if not status then
    io.stderr:write("[watchdog] 板子不可达，无法切卡（仅告警）\n")
    save_state(state)
    return state
  end

  local target = next_failover_slot(status, state)
  if not target then
    io.stderr:write("[watchdog] 没有可用的备卡槽位\n")
    save_state(state)
    return state
  end

  io.stderr:write("[watchdog] 自动切卡 -> slot " .. target .. "\n")
  state.failover_count = state.failover_count + 1
  local out, err = simctl.safe_switch(target, 180)
  local text = tostring(out or err or "")
  if out then
    append_log('{"event":"failover_ok","slot":' .. target .. "}")
    state.down_since = nil
    state.last_rf_reset_at = nil
  else
    state.cooldown_until = simctl.monotonic_s() + COOLDOWN_S
    append_log('{"event":"failover_failed","slot":' .. target ..
      ',"detail":"' .. (text:gsub('"', "'"):gsub("\n", " ")):sub(1, 200) .. '"}')
    io.stderr:write("[watchdog] 故障转移失败: " .. tostring(err or text) .. "\n")
  end
  save_state(state)
  return state
end

local function main()
  os.execute("mkdir -p '" .. STATE_DIR .. "'")
  local state = load_state()
  if arg and arg[1] == "--once" then
    tick_once(state)
    return
  end
  while true do
    tick_once(state)
    sleep(INTERVAL_S)
  end
end

main()
