# 固件 — SIM Switcher 4X (ESP32-C3)

基于 ESP-IDF v5.x（已验证 v5.5.3），目标芯片 ESP32-C3，4 MB Flash，内置双 OTA 分区（`ota_0` / `ota_1`）与启动失败自动回滚。

固件版本：`1.2.0`。

## 1. 首次上电配网与修改 Token

出厂默认：

| 项 | 默认值 | 说明 |
| --- | --- | --- |
| Wi-Fi SSID | `""`（空） | 未配网状态：静默等待串口配网，不连接网络也不刷错误日志 |
| Wi-Fi 密码 | `""`（空） | 同上 |
| HTTP API Token | `change-me-please` | **首次上电后必须修改** |

用 USB-C 把板子直连电脑，打开 USB 串口（115200 8N1），发送以回车结尾的单行命令：

```text
wifi <ssid> <password>
token <your-strong-token>
populated 1,2
status
```

- `wifi ...`：保存到片内存储（NVS，重启不丢）并立即连接；`status` 返回 `wifi_connected: true` 与分配到的 `ip` 即配网成功（SSID 与密码不含空格）。
- `token ...`：修改 HTTP API 鉴权 Token（8–64 字符），立即生效，旧 Token 请求返回 401。
- `populated ...`：声明实际插卡的槽位（逗号分隔、不含空格），例如 `populated 1,2,3,4`。未声明的空槽位不会被自动切入（除非传 `force`）。
- 联网后也可通过 HTTP `POST /config` 修改上述参数。

所有配置（Wi-Fi 凭据、已确认槽位、`populated`、LED 亮度、Token）均保存在片内存储中，重启不丢失；仅在整片擦除 Flash 后恢复默认值。

## 2. 硬件引脚与真值表

| 引脚 | 功能 | 说明 |
| --- | --- | --- |
| `IO6` | `SEL_A` | 一级选通（10 kΩ 串联 + 100 kΩ 下拉） |
| `IO7` | `SEL_B` | 二级选通（同上） |
| `IO5` / `IO4` / `IO0` / `IO1` | `LED1`–`LED4` | 当前槽位指示（PWM 调光）；等待确认切卡期间以 2 Hz 闪烁 |
| `IO3` | `BTN_NEXT` | 低有效；短按仅快闪提示不切卡，长按 ≥2 s 切至下一已插卡槽位并立即锁定 |
| `IO18` / `IO19` | USB-Serial-JTAG | 永久保留，不复用、不进 Deep Sleep |

选通真值表：

| `SEL_A` (IO6) | `SEL_B` (IO7) | 槽位 | 卡座 | 板上位置 | 指示灯 |
| --- | --- | --- | --- | --- | --- |
| 0 | 0 | SIM1 | J3 | 右下 | LED1 (IO5) |
| 0 | 1 | SIM2 | J4 | 右上 | LED2 (IO4) |
| 1 | 0 | SIM3 | J5 | 左下 | LED3 (IO0) |
| 1 | 1 | SIM4 | J6 | 左上 | LED4 (IO1) |

## 3. HTTP JSON API（端口 80）

鉴权头（除 `/health` 外所有端点）：`X-Token: <token>` 或 `Authorization: Bearer <token>`。错误或缺失返回 `401 {"ok":false,"error":"unauthorized"}`。

| 方法与路径 | 鉴权 | 请求 | 说明 |
| --- | --- | --- | --- |
| `GET /health` | 无 | — | 存活探针 `{"ok":true,"fw_version":"1.2.0"}` |
| `GET /status` | 需 | — | 返回完整状态 JSON（见下方示例） |
| `POST /select` | 需 | `{"slot":2,"confirm_timeout_s":180,"force":false}` | `confirm_timeout_s=0` 立即锁定；5–3600 进入等待确认，超时自动回滚 |
| `POST /confirm` | 需 | 无或 `{}` | 确认当前槽位并保存（重启不丢），取消回滚倒计时 |
| `POST /rollback` | 需 | 无或 `{}` | 立即回滚至 `fallback_slot` |
| `POST /config` | 需 | `{"populated":[1,2],"led_brightness":12,"wifi_ssid":"...","wifi_pass":"...","api_token":"..."}` | 全部字段可选，任意组合（Wi-Fi 账号密码需成对提供） |
| `POST /led-test` | 需 | 无 | LED1→4 跑马灯测试，不影响选通脚 |
| `POST /heartbeat` | 需 | 无 | 记录路由器 / CPE 控制端心跳时间戳 |
| `POST /ota` | 需 | 原始 `sim_switcher.bin` 二进制流 | 写入另一 OTA 分区并重启验证（上限约 1.875 MB） |

`GET /status` 响应示例：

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

安全切卡时序（路由器 / CPE 控制端必守）：先关蜂窝射频（如 `AT+CFUN=0`）→ 等 2–3 秒 → `POST /select` → 恢复射频（`AT+CFUN=1`）→ 验网成功再 `POST /confirm`；失败则关射频 → `POST /rollback` → 恢复射频。更详细的集成契约见 [../AGENTS.md](../AGENTS.md)。

## 4. USB-Serial-JTAG 命令行（免鉴权，115200 8N1）

每行一条命令（回车结尾），返回单行紧凑 JSON：

```text
status
select <1-4> [timeout_s] [force]
confirm
rollback
populated <1,2,...>
brightness <0-100>
wifi <ssid> <password>
token <new_token>
ledtest
heartbeat
reboot
help
```

## 5. 编译与升级

在已安装 ESP-IDF v5.x 的机器上执行（将 `<path-to-esp-idf>` 替换为本机安装路径）：

```bash
source <path-to-esp-idf>/export.sh
cd firmware
idf.py build
# 生成 OTA 固件：build/sim_switcher.bin
cd build && esptool.py --chip esp32c3 merge_bin -o sim_switcher_merged.bin @flash_args
```

首次整片 USB 烧录（免按键，自动进入下载模式）：

```bash
esptool --chip esp32c3 --port <port> --baud 460800 \
  --before default-reset --after hard-reset \
  write-flash --flash-mode dio --flash-freq 80m --flash-size 4MB \
  0x0 sim_switcher_merged.bin
```

若自动下载未触发：按住 BOOT（SW2）→ 点按 RST（SW1）→ 松开 BOOT，再重新执行烧录命令。

联网后无线 HTTP OTA 升级（直接 POST `sim_switcher.bin` 二进制流，不要加 JSON 包裹）：

```bash
curl -X POST -H "X-Token: <your-token>" \
  --data-binary @sim_switcher.bin http://<board-ip>/ota
```

或使用示例工具：

```bash
python3 ../examples/python-cli/sim_switcher_ctl.py --url http://<board-ip> ota sim_switcher.bin
```

## 6. 固件行为与开发约束

- 配网后关闭 Wi-Fi 省电，断线自动重连（间隔 1 秒起、最长 30 秒），**绝不因断网自重启或切卡**（避免非 SIM1 运行时触发复位瞬切毛刺）。
- 正常重启恢复已保存的确认槽位；等待确认期间重启自动退回 `fallback_slot`；5 分钟内连续异常重启 ≥3 次强制退回 SIM1。

## 7. 目录结构

```text
CMakeLists.txt        工程根（project sim_switcher）
partitions.csv        双 OTA 分区表（ota_0 / ota_1 各约 1.875 MB）
sdkconfig.defaults    ESP32-C3 / 4 MB / USB 串口 / 回滚 / 看门狗默认配置
main/
  app_config.h        引脚、版本与默认凭据
  main.c              启动流程：片内存储、切换器、串口、Wi-Fi、HTTP 与 OTA 校验
  switcher.c/.h       选通状态机、防失联回滚、按键、LED 与片内存储
  wifi_mgr.c/.h       Wi-Fi 连接与断线重连（未配网静默）
  http_api.c/.h       HTTP JSON API（端口 80）
  serial_cli.c/.h     USB-Serial-JTAG 单行命令
```
