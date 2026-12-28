# AGENTS.md — 给 AI Coding Agent 的工程手册

本文件面向阅读本仓库的 AI Coding Agent / 自动化脚本作者：据此为任意路由器、CPE 或开发板编写宿主侧适配脚本。只写契约与真值，不写背景故事。

固件版本：`1.2.0`（`firmware/main/app_config.h` 的 `FW_VERSION`）。ESP-IDF：v5.x（已验证 v5.5.3）。目标芯片：ESP32-C3，4 MB Flash。

---

## 1. 硬件架构与引脚真值表

信号链：CPE 的 SIM 四线（VSIM/RST/CLK/DAT）经 J2 → ESD 保护 → 一级FSA2567（U3，`SEL_A`）→ 二级 FSA2567（U4/U5，`SEL_B`）→ 四个翻盖Nano SIM 卡座 J3–J6。ESP32-C3 只输出两根选通脚并读回，不触碰 SIM 总线的任何数据脚。

| GPIO | 网络 / 功能 | 说明 |
| --- | --- | --- |
| IO6 | `SEL_A` | 一级选通（驱动 U3）。经 10 kΩ 串联 + 100 kΩ 下拉，固件配 `INPUT_OUTPUT` 可实读 |
| IO7 | `SEL_B` | 二级选通（驱动 U4/U5）。同上 |
| IO5 | LED1 | SIM1 指示，LEDC PWM |
| IO4 | LED2 | SIM2 指示，LEDC PWM |
| IO0 | LED3 | SIM3 指示，LEDC PWM |
| IO1 | LED4 | SIM4 指示，LEDC PWM |
| IO3 | `BTN_NEXT` | 低有效；长按 ≥2 s 切至下一已插卡槽位并立即确认；短按仅快闪提示、不切卡 |
| IO18 | USB D− | **USB-Serial-JTAG 永久保留，禁止复用** |
| IO19 | USB D+ | **USB-Serial-JTAG 永久保留，禁止复用** |
| IO9 | BOOT | 下载模式按键脚（SW2），固件不占用 |
| EN | RST | 复位（SW1） |

LED 为 5 kHz、10-bit LEDC PWM，默认亮度 12（0–100 可调，gamma≈2 曲线）。`pending_confirm` 期间当前卡 LED 以 2 Hz 闪烁。

### 切卡真值表（SEL_A=IO6，SEL_B=IO7）

| SEL_A | SEL_B | 槽位 | 卡座 | 板上位置 | LED |
| --- | --- | --- | --- | --- | --- |
| 0 | 0 | SIM1 | J3 | 右下 | LED1 (IO5) |
| 0 | 1 | SIM2 | J4 | 右上 | LED2 (IO4) |
| 1 | 0 | SIM3 | J5 | 左下 | LED3 (IO0) |
| 1 | 1 | SIM4 | J6 | 左上 | LED4 (IO1) |

硬约束：

- `0,0`（SIM1）是断电/复位默认态：GPIO 高阻或无电时 SEL 被拉低直通 SIM1。
- **禁止 Deep Sleep**，且不得把 IO18/IO19 复用为任何其他用途——USB 带外通道是 Wi-Fi 失联时的救砖路径，丢了它等于丢了最后的手动控制面。
- 切卡瞬间固件自动等待 200 ms 稳定（`SWITCH_SETTLE_MS`）。

## 2. 控制协议

板子有两条等价控制面：局域网 HTTP JSON API（主）与 USB-Serial-JTAG单行命令（备）。所有响应均为单行/单体 JSON。

### 2.1 HTTP JSON API（端口 80）

鉴权（除 `/health` 外所有端点）：请求头 `X-Token: <token>` 或`Authorization: Bearer <token>`。无/错 Token 返回`401 {"ok":false,"error":"unauthorized"}`。出厂默认 Token 是占位值，首次上电后应经串口 `token ...` 改掉（见 `firmware/README.md`）。

| 方法与路径 | 鉴权 | 请求 | 成功响应 |
| --- | --- | --- | --- |
| `GET /health` | 无 | — | `{"ok":true,"fw_version":"1.2.0"}` |
| `GET /status` | 需 | — | 见下方状态 JSON |
| `POST /select` | 需 | `{"slot":2,"confirm_timeout_s":180,"force":false}` | 状态 JSON |
| `POST /confirm` | 需 | 无体或 `{}` | 状态 JSON |
| `POST /rollback` | 需 | 无体或 `{}` | 状态 JSON |
| `POST /config` | 需 | 见下方 | 状态 JSON |
| `POST /led-test` | 需 | 无体 | `{"ok":true,"led_test_started":true}` |
| `POST /heartbeat` | 需 | 无体 | `{"ok":true,"last_heartbeat_ago_s":0}` |
| `POST /ota` | 需 | 原始二进制固件流（`sim_switcher.bin`） | `{"ok":true,"rebooting":true,"target_partition":"ota_1"}` |

`POST /select` 参数：

- `slot`：必填整数 1–4。
- `confirm_timeout_s`：可选，默认 180；`0` = 立即确认锁定；非 0 时必须在5–3600 内，否则 400。非 0 进入 `pending_confirm`，超时自动回滚到`fallback_slot`。
- `force`：可选布尔，默认 `false`。目标槽位未被声明在 `populated` 内时，无 `force` 返回 400，`force:true` 才允许切入（调试用）。

`POST /config` 参数（全部可选，任意组合；JSON 体上限 1024 字节）：

```json
{"populated":[1,2],"led_brightness":12,"wifi_ssid":"MySSID","wifi_pass":"secret-pass","api_token":"new-token-8chars"}
```

- `populated`：1–4 的数组（去重为位掩码存 NVS），不能为空集。
- `led_brightness`：整数 0–100。
- `wifi_ssid` + `wifi_pass`：必须成对出现；写入 NVS 后固件以新凭据重连。
- `api_token`：8–64 字符。

`POST /ota`：请求体就是整份 `sim_switcher.bin`（不要加 JSON 包裹、不要base64）。长度超过目标 OTA 分区（约 1.875 MB）返回 413。写入成功后设备约 500 ms 后重启进入新分区。

状态 JSON（`GET /status` 及多数 POST 的响应都是它）：

```json
{
  "ok": true,
  "slot": 2,
  "gpio": {"sel_a": 0, "sel_b": 1},
  "state": "pending_confirm",
  "pending_rollback_in_s": 173,
  "confirmed_slot": 1,
  "fallback_slot": 1,
  "populated": [1, 2],
  "led_brightness": 12,
  "last_switch_reason": "api_select",
  "boot_id": 7,
  "abnormal_reboots": 0,
  "uptime_s": 12345,
  "last_heartbeat_ago_s": -1,
  "wifi_connected": true,
  "wifi_ssid": "MySSID",
  "ip": "192.168.1.100",
  "mac": "aa:bb:cc:dd:ee:ff",
  "wifi_rssi": -57,
  "reset_reason": "poweron",
  "ota_partition": "ota_0",
  "fw_version": "1.2.0"
}
```

字段语义（写宿主逻辑时按此精确理解，不要猜）：

- `slot`：当前物理选通槽位；`gpio.sel_a/sel_b`：两根选通脚的**实读电平**，二者应永远一致，不一致说明硬件异常，应告警并尝试射频复位。
- `state`：`"confirmed"` 或 `"pending_confirm"`。
- `pending_rollback_in_s`：回滚还剩秒数（`confirmed` 时为 0）。
- `confirmed_slot`：已写入 NVS 锁定的槽位（重启后恢复它）。
- `fallback_slot`：`pending_confirm` 超时/回滚的目标槽位。
- `boot_id`：单调递增的启动计数（存 NVS），任何下降/跳变都意味着板子重启过。
- `abnormal_reboots`：连续异常复位计数；运行满 300 s 后清零；达到 3 时固件强制回落 SIM1 并把 `confirmed_slot` 改写为 1。
- `last_switch_reason`：最近一次切换来源，如 `api_select` / `serial_select` /`api_confirm` / `rollback_timeout` / `rollback_api` / `button` / `boot_restore` /`bootloop_fallback`。
- `uptime_s` 回零 + `boot_id` 增加 = 发生过重启（见 §3 复位毛刺）。

错误响应统一为 `{"ok":false,"error":"<message>"}`：400 参数错误、401 未鉴权、413 OTA 过大、500 内部错误。

### 2.2 USB-Serial-JTAG 命令行（115200 8N1，无鉴权）

每行一条命令（回车结尾），返回单行紧凑 JSON。命令全集：

| 命令 | 说明 |
| --- | --- |
| `status` | 返回状态 JSON（同 `/status`） |
| `select <1-4> [timeout_s] [force]` | 安全切卡；如 `select 2 180`；`select 2 0` 立即锁定 |
| `confirm` | 确认当前槽位 |
| `rollback` | 立即回滚到 `fallback_slot` |
| `populated <1,2,...>` | 声明已插卡槽位，如 `populated 1,2` |
| `brightness <0-100>` | LED 亮度 |
| `wifi <ssid> <password>` | 配 Wi-Fi（密码不得含空格），立即连接并持久化 |
| `token <new_token>` | 改 HTTP Token（≥8 字符） |
| `ledtest` | LED 跑马灯测试 |
| `heartbeat` | 记录宿主心跳时间戳 |
| `reboot` | 软重启 |
| `help` | 返回可用命令清单 |

未知命令返回 `{"ok":false,"error":"unknown command (try: help)"}`。

> 首次上电（NVS 无 Wi-Fi 凭据）时固件静默未配网：不连接、不打日志刷屏，
> 等用户经本串口发 `wifi ...` 后立即连接。串口是首次配网的唯一入口。

## 3. 宿主 / CPE 侧集成契约（必守）

### 3.1 严禁热切 SIM —— 安全切卡时序

**模组给 SIM 供电通信时禁止拨动选通脚。** 所有自动/远程切卡必须走：

```text
1. 关闭蜂窝射频或 SIM 供电      AT+CFUN=0（或关闭飞行模式 / 断 SIM 电）
2. 等待 2–3 s（等模组完全释放 SIM）
3. POST /select {"slot":N,"confirm_timeout_s":180}
4. 恢复射频                      AT+CFUN=1
5. 校验网络连通（拨号成功 + 能出网探测）
6. 成功 → POST /confirm；失败 → 关闭射频 → POST /rollback → 恢复射频 → 再验网
```

- 默认 `confirm_timeout_s` 建议 180 s，足够覆盖「整机重启类恢复路径」（约 2–3 分钟）加拨号验网。若宿主切卡路径需要整机重启，按实测把该值放大到重启耗时 + 60 s。
- **首次激活未实名 / 新入网的卡**：确认其能注册网络前不要急着锁定——做法是传 `confirm_timeout_s=0` 立即锁定并暂停宿主的自动故障转移，等人工确认或在受控窗口完成实名/激活后再恢复自动策略；切勿在未验证时用长超时反复试切，以免回滚震荡把好卡也切走。
- `select` 返回 400 且提示 unpopulated 时，说明宿主声明的 `populated`与目标槽位不一致：先修声明，不要默认加 `force`。

参考实现：`examples/python-cli/sim_switcher_ctl.py` 的 `safe-switch` 子命令（含 `--modem-off-cmd / --modem-on-cmd / --probe-cmd` 钩子）、`examples/openwrt-cpe/simctl.lua` 的 `safe` / `activate` 子命令。

### 3.2 复位瞬切 SIM1 毛刺与 boot_id 自愈

非 SIM1 槽位运行时，ESP32 复位的 50–200 ms 内 GPIO 高阻，通路瞬时回SIM1，可能让模组掉卡。双侧策略：

- **固件侧**：禁止因 Wi-Fi 断线触发自重启。已实现为 Wi-Fi 指数退避重连（1 s 起、封顶 30 s）+ 关闭省电（`WIFI_PS_NONE`）；断网只重连，绝不切卡、绝不重启。二次开发时不得引入「断网重启自愈」。
- **宿主侧**：轮询 `/status` 保存上次 `boot_id` 与 `uptime_s`。发现`boot_id` 跳变（或 `uptime_s` 回零）且当前槽位非 SIM1、同时链路异常时，主动补一次射频复位（`AT+CFUN=0` → 等待 → `AT+CFUN=1`）重认卡，不要假定重启对 SIM2–SIM4 无感。`examples/openwrt-cpe/watchdog.lua`已实现此自愈。

### 3.3 某些模组切卡后管理面缓存旧 ICCID

部分蜂窝模组 / CPE 固件（如中兴系平台）在 `CFUN=0→1` 切换 SIM 后，其**管理面接口**（`ubus` / Web 界面 / 厂商查询命令）可能仍返回缓存的旧 ICCID，而实际射频面已经在读新卡。验证换卡结果时：

- 优先以**实时模组状态**（重新注册是否成功、当前驻网卡的实时 AT 状态）或**直接网络连通性探测**（拨号成功 + 出网）为准；
- 不要单凭管理面缓存的 ICCID 判定「没切过去」而反复重切——反复切卡本身会抖掉现网连接。

### 3.4 其他必守项

- 决策单点在宿主：板子只做执行与离线兜底（回滚倒计时、断电直通 SIM1、异常重启回落 SIM1），不做流量/信号判定。宿主负责探测、限流与冷却：连续断网数分钟且射频复位一次仍失败才允许自动切卡；同一自然日自动切卡上限、被回滚槽位冷却期、空槽不参与轮询——参考 `watchdog.lua`。
- 板子不控制 CPE 供电（无继电器/MOSFET 在电源回路里）：CPE 死机需断电重启时，请在 CPE 电源侧另配智能插座，不要指望切换板。
- 定期 `POST /heartbeat`（或串口 `heartbeat`）仅用于诊断端显示心跳年龄；固件不会因心跳缺失自动切卡，不要把它当看门狗契约。

## 4. 固件二次开发、编译与烧录

工程在 `firmware/`，ESP-IDF v5.x，目标 esp32c3，双 OTA 分区（`ota_0`/`ota_1` 各约 1.875 MB，见 `firmware/partitions.csv`），bootloader 回滚已在 `sdkconfig.defaults` 打开。

```bash
# 1) 载入 ESP-IDF 环境（路径以本机安装为准）
source <path-to-esp-idf>/export.sh
# 2) 编译
cd firmware && idf.py build
# 产物：firmware/build/sim_switcher.bin
# 3) 合并整片镜像（bootloader + partition_table + app + ota_data）
cd build && esptool.py --chip esp32c3 merge_bin -o sim_switcher_merged.bin @flash_args
```

首次整片烧录（免按键，USB-Serial-JTAG 自动下载）：

```bash
esptool --chip esp32c3 --port <port> --baud 460800 \
  --before default-reset --after hard-reset \
  write-flash --flash-mode dio --flash-freq 80m --flash-size 4MB \
  0x0 sim_switcher_merged.bin
```

若自动下载未进模式：按住 BOOT（SW2）→ 点按 RST（SW1）→ 松开 BOOT。

无线 OTA（已配网后）：

```bash
curl -X POST -H "X-Token: <token>" --data-binary @firmware/build/sim_switcher.bin http://<board-ip>/ota
# 或用示例工具：python3 examples/python-cli/sim_switcher_ctl.py --url http://<board-ip> ota firmware/build/sim_switcher.bin
```

二次开发约束（改代码时不要破坏）：

- 默认凭据只能是占位值：`DEFAULT_WIFI_SSID ""`、`DEFAULT_WIFI_PASS ""`、`DEFAULT_API_TOKEN "change-me-please"`；禁止把任何真实 Wi-Fi、Token、IP、MAC、ICCID 写进源码、注释或测试数据。
- SSID 为空（未配网）时保持静默：不尝试连接空 SSID、不刷错误日志，待串口 `wifi ...` 后再连；保留 `WIFI_PS_NONE` 与指数退避重连。
- IO18/IO19 永久保留 USB-Serial-JTAG；禁止 Deep Sleep；禁止 Wi-Fi 断线自重启。
- OTA 新镜像必须能通过 bootloader 校验（分区大小、回滚开关），不要关闭`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`。

更细的固件说明见 [`firmware/README.md`](firmware/README.md)；硬件细节见[`docs/hardware.md`](docs/hardware.md) 与 [`docs/BOM.md`](docs/BOM.md)。
