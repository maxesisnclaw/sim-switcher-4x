# OpenWrt / Linux CPE 示例（Lua）

面向带 AT 串口或 ubus / modem 控制接口的 5G/4G CPE（OpenWrt 或通用Linux）的参考实现：安全切卡编排 + 断网看门狗。板子侧协议见仓库根目录 [`../../AGENTS.md`](../../AGENTS.md) §2–3，本目录只写宿主侧。

## 文件

| 文件 | 作用 |
| --- | --- |
| `config.example.json` | 配置模板（占位地址/Token/槽位名）。复制为同目录 `config.json` 后填真值；`config.json` 已被根 `.gitignore` 排除，不要提交 |
| `simctl.lua` | 切卡编排：`status` / `select` / `safe` / `activate` / `rollback` / `rf-reset`，含文件锁与三个模组钩子 |
| `watchdog.lua` | 30 秒探活一轮：断网先射频复位、再按限流故障转移；`boot_id` 跳变自愈 |

依赖：Lua 5.1+（脚本已避开版本差异写法）、系统 `curl`、`ping`、`sleep`。HTTP 与 JSON 只用了 curl 子进程 + 最小字段抽取，无第三方 Lua 库依赖；正式部署到具体平台时可换成平台原生的 ubus JSON / HTTP 库。

## 架构

```text
  ┌────────────────── CPE / 路由器（宿主，唯一决策者）──────────────────┐
  │  watchdog.lua ──30s探活──► probe_wan() ──不通满30min──► 自动切卡    │
  │       │  断网5min先 rf-reset            │ boot_id跳变+非SIM1异常     │
  │       ▼                                 ▼                            │
  │  simctl.lua ──文件锁互斥──► safe: CFUN=0→等3s→select→CFUN=1→验网→confirm│
  │       ▲                                 │ 失败                       │
  │  activate（人工）───────────────────────┴──► rollback（固件倒计时兜底）│
  └───────┬───────────────────────────────────────────────────────────────┘
          │ Wi-Fi HTTP JSON（X-Token）/ 备用 USB 串口（见 python-cli 示例）
          ▼
     SIM Switcher 4X 板（执行器）：选通 GPIO、回滚倒计时、NVS 锁定、断电直通 SIM1
          │  J2 四线
          ▼
     蜂窝模组 SIM 接口
```

## 安全切卡顺序（simctl.lua safe）

1. `modem_rf_off()` 关射频 / 断 SIM 供电（示例钩子发 `AT+CFUN=0`）；
2. 等待 `settle_s`（默认 3 秒）；
3. `POST /select {"slot":N,"confirm_timeout_s":180}`；
4. `modem_rf_on()` 恢复射频（`AT+CFUN=1`）；
5. 反复 `probe_wan()` 验网，通了 `POST /confirm` 锁定；
6. 验网窗口耗尽 → `POST /rollback` 回滚并恢复射频。

`activate <slot>` 是给「刚激活、还没实名/入网验证」的新卡用的：`confirm_timeout_s=0` 立即锁定，并在状态目录写 `maintenance_pause`，watchdog 见到后暂停自动故障转移，直到人工删除该文件恢复。

## watchdog.lua 策略

- 每 30 秒一轮；断网计时用 `/proc/uptime` 单调时钟（状态文件`watchdog-state.json` 存在则续算，中断重启不归零误判）。
- 断网 ≥300 秒：先做一次射频复位（`CFUN=0→1`），不直接切卡。
- 断网 ≥1800 秒且射频复位后仍不通：按 `populated` 顺序切到下一备卡，受三重限流约束——同自然日自动切卡 ≤2 次、失败槽位冷却 60 分钟、维护暂停标志存在时不自动切。
- `boot_id` 跳变 + 非 SIM1 + 链路异常：先补一次射频复位（对应固件复位瞬切 SIM1 毛刺的宿主自愈，见 `AGENTS.md` §3.2），恢复了就不切卡。
- 状态与日志只写 `state_dir`（默认 `/tmp/sim-switcher`，tmpfs），不落闪存磨损；`failover-log.jsonl` 每行一条事件便于回溯。

## 适配不同品牌 CPE：只改三个钩子

`simctl.lua` 里 `modem_rf_off()` / `modem_rf_on()` / `probe_wan()` 被集中标注为「适配层」，默认实现是通用 AT 写法示意：

- 关射频：向 `config.json` 的 `modem.at_device` 发 `AT+CFUN=0`；
- 开射频：发 `AT+CFUN=1`；
- 验网：`ping` 配置里的探活目标 IP（任意通即算联网）。

替换到你的设备时：

- 若平台有 ubus / 厂商接口（如飞行模式开关、停用/启用当前数据会话），把钩子函数体换成对应命令即可，`safe`/`activate`/watchdog 的时序与限流逻辑不用动；
- 若设备有可写的 AT 口，请按模组手册补齐回包校验（等 `OK`/`ERROR`与超时）后再上线自动策略——默认的单向写入只为演示控制面顺序；
- 若某模组 `CFUN=0→1` 后管理面缓存旧 ICCID，验网以 `probe_wan()`的真实连通性为准，不要用管理面缓存值判失败（见 `AGENTS.md` §3.3）；
- 探活目标优先选绕过代理、直达运营商 DNS 的 IP（示例用阿里/腾讯的公共 DNS 地址）；部署时换成你网络实际可达的目标。

## 配置说明（config.example.json）

| 字段 | 含义 |
| --- | --- |
| `board_url` | 板子 HTTP 地址，如 `http://192.168.1.100`（与板子同一局域网可达） |
| `token` | HTTP Token，与板子串口 `token` 命令设的值一致；可用环境变量 `SIM_SWITCHER_TOKEN` 覆盖，代码不硬编码真值 |
| `confirm_timeout_s` / `settle_s` | 回滚窗口与关射频后的等待；整机重启类恢复路径需把前者放大到重启耗时 + 60 s |
| `probe.targets` | 验网探活 IP 列表（任意通即联网） |
| `probe.failover_after_s` | watchdog 连续断网多久才允许自动切卡（示例 1800 秒） |
| `failover.daily_limit` / `cooldown_s` | 每日自动切卡上限 / 失败槽位冷却 |
| `failover.populated` / `failover.order` | 已插卡槽位声明与故障转移尝试顺序；首次部署请与板子 `populated` 配置保持一致（可读板子 `/status` 核对） |
| `failover.slots` | 槽位展示名与是否允许自动切入（示例占位名，请改成你自己的卡用途标注） |
| `modem.at_device` | AT 串口路径，留空时钩子只向 stderr 打印将发送的命令（调试模式） |

> 上线自动故障转移前，请先手动执行一次 `simctl.lua safe` 联调三个钩子与切卡恢复耗时，确认无误再启动 `watchdog.lua`。
