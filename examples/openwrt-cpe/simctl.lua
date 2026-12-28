#!/usr/bin/env lua
-- SIM Switcher 4X 宿主侧安全切卡编排（OpenWrt / 通用 Linux Lua 参考实现）
--
-- 用法:
--   lua simctl.lua status
--   lua simctl.lua select <1-4> [--timeout 180] [--force]
--   lua simctl.lua safe <1-4> [--timeout 180]     -- 完整安全切卡（推荐自动路径）
--   lua simctl.lua activate <1-4>                 -- 人工激活：立即锁定+暂停自动转移
--   lua simctl.lua rollback
--   lua simctl.lua rf-reset                       -- 只做一次射频复位（CFUN 0->1）
--
-- 配置: 同目录 config.json（由 config.example.json 复制改值），或环境变量
--   SIM_SWITCHER_URL / SIM_SWITCHER_TOKEN 覆盖。
-- 模组控制钩子 modem_rf_off/on、probe_wan 在下方集中定义，适配不同
-- 品牌 CPE 时只改这三个函数（见 README.md）。

local M = {}

-- ---------------------------------------------------------------------------
-- 配置与小工具
-- ---------------------------------------------------------------------------
local function script_dir()
  local src = arg and arg[0] or ""
  local dir = src:match("^(.*)/[^/]*$")
  return dir or "."
end

local function read_file(path)
  local fh = io.open(path, "r")
  if not fh then return nil end
  local data = fh:read("*a")
  fh:close()
  return data
end

local function json_escape(s)
  return (tostring(s):gsub('[%z\1-\31\\"]', function(c)
    if c == '"' then return '\\"' end
    if c == "\\" then return "\\\\" end
    return string.format("\\u%04x", c:byte())
  end))
end

-- 极简 JSON 取值（只用于板子状态回包里几个已知字段；正式项目建议换
-- cjson/lua-cjson 或 ubus JSON 解析，不要把这个当通用解析器）
local function json_num(text, key)
  local v = text:match('"' .. key .. '"%s*:%s*(-?%d+)')
  return v and tonumber(v) or nil
end
local function json_str(text, key)
  return text:match('"' .. key .. '"%s*:%s*"([^"]*)"')
end
local function json_bool(text, key)
  local v = text:match('"' .. key .. '"%s*:%s*(true|false)')
  return v == "true"
end

local function shell_quote(s)
  return "'" .. tostring(s):gsub("'", "'\\''") .. "'"
end

local function run(cmd)
  local fh = io.popen(cmd .. " 2>/dev/null")
  if not fh then return nil, -1 end
  local out = fh:read("*a") or ""
  local ok, _, code = fh:close()
  if type(ok) == "number" then code = ok end  -- Lua 5.1: close 返回退出码
  return out, code
end

local function sleep(sec)
  os.execute("sleep " .. tonumber(sec))
end

local function monotonic_s()
  -- 单调时钟：优先 /proc/uptime，避免系统时间回拨影响断网计时
  local up = read_file("/proc/uptime")
  local v = up and up:match("^([%d%.]+)")
  if v then return tonumber(v) end
  return os.time()
end
M.monotonic_s = monotonic_s

-- ---------------------------------------------------------------------------
-- 配置加载
-- ---------------------------------------------------------------------------
local function load_config()
  local cfg = {
    board_url = os.getenv("SIM_SWITCHER_URL") or "http://192.168.1.100",
    token = os.getenv("SIM_SWITCHER_TOKEN") or "change-me-please",
    confirm_timeout_s = 180,
    settle_s = 3,
    state_dir = "/tmp/sim-switcher",
  }
  local path = script_dir() .. "/config.json"
  local raw = read_file(path)
  if raw then
    -- 只抽取本脚本需要的字段（避免引入 JSON 库依赖；字段名与
    -- config.example.json 对应，改配置结构时同步这里）
    cfg.board_url = json_str(raw, "board_url") or cfg.board_url
    cfg.token = json_str(raw, "token") or cfg.token
    cfg.confirm_timeout_s = json_num(raw, "confirm_timeout_s") or cfg.confirm_timeout_s
    cfg.settle_s = json_num(raw, "settle_s") or cfg.settle_s
    cfg.state_dir = json_str(raw, "state_dir") or cfg.state_dir
    cfg.at_device = json_str(raw, "at_device") or ""
    local targets = {}
    local targets_raw = raw:match('"targets"%s*:%s*%[([^%]]*)%]')
    if targets_raw then
      for t in targets_raw:gmatch('"([^"]+)"') do
        targets[#targets + 1] = t
      end
    end
    if #targets > 0 then cfg.probe_targets = targets end
  end
  if not cfg.probe_targets then
    cfg.probe_targets = { "223.5.5.5", "119.29.29.29" }
  end
  cfg.at_device = cfg.at_device or ""
  return cfg
end

local cfg = load_config()

-- ---------------------------------------------------------------------------
-- 板子 HTTP API（用 curl 子进程，无第三方 Lua 库依赖）
-- ---------------------------------------------------------------------------
local function board_request(method, path, body)
  local cmd_parts = { "curl", "-fsS", "-m", "15", "-X", method,
    "-H", shell_quote("X-Token: " .. cfg.token) }
  if body then
    cmd_parts[#cmd_parts + 1] = "-H"
    cmd_parts[#cmd_parts + 1] = shell_quote("Content-Type: application/json")
    cmd_parts[#cmd_parts + 1] = "--data-binary"
    cmd_parts[#cmd_parts + 1] = shell_quote(body)
  end
  cmd_parts[#cmd_parts + 1] = shell_quote(cfg.board_url .. path)
  local out, code = run(table.concat(cmd_parts, " "))
  if code ~= 0 then return nil, out end
  return out, code
end

local function board_status()
  local out, err = board_request("GET", "/status")
  if not out then return nil, err end
  return {
    raw = out,
    ok = json_bool(out, "ok"),
    slot = json_num(out, "slot"),
    state = json_str(out, "state"),
    confirmed_slot = json_num(out, "confirmed_slot"),
    fallback_slot = json_num(out, "fallback_slot"),
    boot_id = json_num(out, "boot_id"),
    uptime_s = json_num(out, "uptime_s"),
    wifi_connected = json_bool(out, "wifi_connected"),
  }
end

local function board_select(slot, timeout_s, force)
  local body = string.format('{"slot":%d,"confirm_timeout_s":%d,"force":%s}',
    slot, timeout_s, force and "true" or "false")
  return board_request("POST", "/select", body)
end

local function board_confirm()
  return board_request("POST", "/confirm", "{}")
end

local function board_rollback()
  return board_request("POST", "/rollback", "{}")
end

M.board_status = board_status

-- ---------------------------------------------------------------------------
-- 模组钩子（适配层：把下面三个函数换成你 CPE 的真实控制方式）
--
-- 通用 AT 示例（仅作写法示范，设备路径/波特率/命令通道按实机确认）:
--   关射频:  echo -e "AT+CFUN=0\r" > /dev/ttyUSB2   （等 OK 后再往下走）
--   开射频:  echo -e "AT+CFUN=1\r" > /dev/ttyUSB2
--   查注册:  AT+CEREG? / AT+CGREG? / AT+CSQ（按模组手册核对）
-- OpenWrt 厂商平台也可以走 ubus / 飞行模式开关，这里只示范 AT 直写。
-- ---------------------------------------------------------------------------
local function at_send(cmd)
  if cfg.at_device == "" then
    io.stderr:write("[simctl] (dry) AT -> " .. cmd .. "\n")
    return true
  end
  -- 注意：真实串口读写应处理回包 OK/ERROR 与超时；这里仅演示单向写入，
  -- 落地时请换成带回包校验的串口读写（见 README 的适配说明）。
  local fh = io.open(cfg.at_device, "w")
  if not fh then return false end
  fh:write(cmd .. "\r\n")
  fh:flush()
  fh:close()
  return true
end

local function modem_rf_off()
  return at_send("AT+CFUN=0")  -- 最小功能模式：停射频并释放 SIM
end

local function modem_rf_on()
  return at_send("AT+CFUN=1")  -- 恢复射频，模组重新注册并重认 SIM
end

local function probe_wan()
  -- 任意一个探活目标通即视为联网（绕过代理直测蜂窝面）
  for _, target in ipairs(cfg.probe_targets) do
    local _, code = run("ping -c 2 -W 3 " .. shell_quote(target))
    if code == 0 then return true end
  end
  return false
end
M.modem_rf_off, M.modem_rf_on, M.probe_wan = modem_rf_off, modem_rf_on, probe_wan

-- ---------------------------------------------------------------------------
-- 文件锁（flock 优先：watchdog 与手动切卡互斥，防并发拨动选通脚）
-- ---------------------------------------------------------------------------
local function exec_ok(cmd)
  local ok = os.execute(cmd)
  return ok == true or ok == 0  -- Lua 5.1 返回退出码, 5.2+ 返回 true
end

local function with_lock(fn)
  -- 原子 mkdir 作互斥锁（tmpfs 上足够用）；如平台有 flock(1) 或
  -- LuaLock 库，可换成 fd 锁并在 fn 执行期间持有。
  os.execute("mkdir -p " .. shell_quote(cfg.state_dir))
  local lock_path = cfg.state_dir .. "/simctl.lockdir"
  local tries = 0
  while not exec_ok("mkdir " .. shell_quote(lock_path) .. " 2>/dev/null") and tries < 30 do
    sleep(1)
    tries = tries + 1
  end
  local ok, result = pcall(fn)
  os.execute("rmdir " .. shell_quote(lock_path) .. " 2>/dev/null")
  if not ok then error(result) end
  return result
end

local function write_state(name, text)
  os.execute("mkdir -p " .. shell_quote(cfg.state_dir))
  local fh = io.open(cfg.state_dir .. "/" .. name, "w")
  if fh then fh:write(text) fh:close() end
end

-- ---------------------------------------------------------------------------
-- 安全切卡 / 激活 / 回滚
-- ---------------------------------------------------------------------------
local function do_rollback_after_failure(safely)
  io.stderr:write("[simctl] 回滚: 关射频 -> rollback -> 开射频\n")
  modem_rf_off()
  sleep(cfg.settle_s)
  local out = board_rollback()
  modem_rf_on()
  if safely then sleep(30) end
  return out
end

local function safe_switch(slot, timeout_s)
  return with_lock(function()
    modem_rf_off()
    sleep(cfg.settle_s)
    local out = board_select(slot, timeout_s, false)
    if not out then
      modem_rf_on()
      return nil, "select 失败，已恢复射频"
    end
    modem_rf_on()
    -- 验网窗口：给模组重新注册+拨号时间，期间反复探活
    for _ = 1, 12 do
      sleep(10)
      if probe_wan() then
        local confirmed = board_confirm()
        write_state("last-switch.json", string.format(
          '{"slot":%d,"at":%d}\n', slot, os.time()))
        return confirmed, nil
      end
    end
    local rolled = board_rollback()
    modem_rf_on()
    return nil, "新卡验网失败已 rollback: " .. tostring(rolled)
  end)
end

M.safe_switch = safe_switch

local function activate(slot)
  -- 人工激活未实名的卡：立即锁定（timeout=0），并写维护暂停标志，
  -- watchdog 见标志即暂停自动故障转移，直到人工清除。
  return with_lock(function()
    modem_rf_off()
    sleep(cfg.settle_s)
    local out = board_select(slot, 0, false)
    modem_rf_on()
    write_state("maintenance_pause", tostring(os.time()))
    return out, nil
  end)
end

-- ---------------------------------------------------------------------------
-- CLI
-- ---------------------------------------------------------------------------
local function usage()
  io.stderr:write(table.concat({
    "用法:",
    "  lua simctl.lua status",
    "  lua simctl.lua select <1-4> [--timeout 180] [--force]",
    "  lua simctl.lua safe <1-4> [--timeout 180]",
    "  lua simctl.lua activate <1-4>",
    "  lua simctl.lua rollback",
    "  lua simctl.lua rf-reset",
    "",
  }, "\n"))
end

local function parse_args(argv)
  local opts = { timeout = cfg.confirm_timeout_s, force = false }
  local positional = {}
  local i = 1
  while i <= #argv do
    if argv[i] == "--timeout" and argv[i + 1] then
      opts.timeout = tonumber(argv[i + 1]); i = i + 2
    elseif argv[i] == "--force" then
      opts.force = true; i = i + 1
    else
      positional[#positional + 1] = argv[i]; i = i + 1
    end
  end
  return positional, opts
end

local function main(argv)
  local pos, opts = parse_args(argv)
  local cmd = pos[1]
  if cmd == "status" then
    local st = board_status()
    if not st then io.stderr:write("板子不可达\n") return 1 end
    print(st.raw)
    return 0
  elseif cmd == "select" then
    local slot = tonumber(pos[2])
    if not slot then usage() return 2 end
    local out = board_select(slot, opts.timeout, opts.force)
    print(out or "select 失败")
    return out and 0 or 1
  elseif cmd == "safe" then
    local slot = tonumber(pos[2])
    if not slot then usage() return 2 end
    local out, err = safe_switch(slot, opts.timeout)
    if out then print(out) return 0 end
    io.stderr:write(tostring(err) .. "\n")
    return 1
  elseif cmd == "activate" then
    local slot = tonumber(pos[2])
    if not slot then usage() return 2 end
    local out, err = activate(slot)
    if out then print(out) return 0 end
    io.stderr:write(tostring(err) .. "\n")
    return 1
  elseif cmd == "rollback" then
    modem_rf_off(); sleep(cfg.settle_s)
    local out = board_rollback()
    modem_rf_on()
    print(out or "rollback 失败")
    return out and 0 or 1
  elseif cmd == "rf-reset" then
    modem_rf_off(); sleep(cfg.settle_s); modem_rf_on()
    print("rf reset done")
    return 0
  else
    usage()
    return 2
  end
end

-- 作为脚本直接运行时执行 CLI；被 watchdog require 时只导出钩子。
if arg and arg[0] and arg[0]:match("simctl%.lua$") then
  os.exit(main(arg))
end

return M
