# SIM Switcher 4X

4 卡位 ESP32-C3 电子 SIM 切换板：把蜂窝路由器 / CPE 的单个 Nano SIM 接口电子切换到 4 个翻盖 Nano SIM 卡座（SIM1–SIM4）之一，无需拆机换卡。

## 功能概览

- **4 选 1 电子切换**：三颗 FSA2567 模拟开关两级选通，4 路白色 LED 指示当前卡，长按板载 `BTN_NEXT`（≥2 秒）本地轮换到下一个已插卡槽位。
- **Wi-Fi HTTP JSON API**（端口 80，Token 鉴权）：提供 `status`、`select`、`confirm`、`rollback`、`config`、`ota` 等接口，完整说明见 [firmware/README.md](firmware/README.md)。
- **USB 串口命令行**（USB-C 直连，115200 8N1，免鉴权）：与 HTTP API 功能一致的单行命令，Wi-Fi 不通时仍可直接配网、切卡与救援。
- **防失联回滚**：远程切卡默认进入等待确认状态并启动倒计时（默认 180 秒）；收到 `confirm` 才保存（重启不丢），超时未确认自动切回原槽位，防止路由器切卡断网后失联。
- **双分区无线 OTA**：支持 `ota_0` / `ota_1` 双分区升级与启动回滚，新固件启动失败自动退回旧分区，详见 [firmware/README.md](firmware/README.md#5-编译与升级)。
- **断电 SIM1 硬件直通**：USB 断电或板载主控复位期间，硬件自动导通 SIM1，路由器 / CPE 仍可使用 SIM1 上网（边界见下文）。

![顶层走线与位号预览](docs/images/pcb_top.png)

## 快速上手

### 1. 上电与连接

用 USB-C 线给板子供电（5 V），或直连电脑 USB 口同时打开串口配置。

> 请使用合规 5 V USB-C 供电，详见下文 [硬件边界与注意事项](#硬件边界与注意事项)。

### 2. 首次配网（串口）

用任意串口工具打开板子枚举出的 USB 串口（115200 8N1，回车结尾），依次发送：

```text
wifi <ssid> <password>
token <your-strong-token>
populated 1,2
status
```

- `wifi ...`：保存到片内存储（NVS，重启不丢）并立即连接；连接成功后 `status` 中的 `wifi_connected` 为 `true`，`ip` 为板子的局域网地址。
- `token ...`：设置 HTTP API 鉴权 Token（8–64 字符）。**首次上电后请务必修改默认值**。
- `populated 1,2`：声明实际插卡的槽位（逗号分隔，如 `1,2,3,4`），未声明的空槽位不会被自动切入（除非显式传 `force`）。

### 3. 切卡

- **HTTP（推荐，路由器 / CPE 控制端使用）**：先关闭蜂窝射频或断 SIM 供电 → 调 `POST /select` → 恢复射频 → 验网成功再 `POST /confirm`。完整时序见 [firmware/README.md](firmware/README.md#3-http-json-api端口-80) 与 [examples/openwrt-cpe/](examples/openwrt-cpe/README.md)。
- **串口**：`select 2 180` → `confirm`（带超时回滚）；`select 2 0` 立即锁定；异常时发 `rollback` 退回原卡。
- **板载按键**：长按 `BTN_NEXT` ≥2 秒轮换到下一个已插卡槽位并立即锁定；短按仅快闪提示，不切卡。

### 4. 对接你的路由器 / CPE

- [examples/python-cli/](examples/python-cli/README.md)：纯 Python 3 标准库实现的 HTTP / 串口控制工具，支持 `status`、`select`、`safe-switch`、`ota` 等命令。
- [examples/openwrt-cpe/](examples/openwrt-cpe/README.md)：OpenWrt 蜂窝 CPE 的 Lua 编排脚本（安全切卡、新卡激活与 30 秒探活看门狗），模组 AT 命令位置留了空函数，替换为目标设备的命令即可使用。

如果使用 AI Coding Agent 编写适配脚本，可直接把本仓库交给它并让它阅读根目录 [AGENTS.md](AGENTS.md)，里面整理了完整的引脚真值表、HTTP / 串口协议、切卡时序与编译烧录命令。

## 硬件边界与注意事项

板卡 48 × 50 mm，4 层，全部器件顶层贴片。完整引脚、接线与 BOM 见 [docs/hardware.md](docs/hardware.md) 与 [docs/BOM.md](docs/BOM.md)。

- **USB-C 供电须合规**：USB-C 口按规范在 CC1/CC2 分别接有独立 5.1 kΩ 下拉电阻，支持标准 5 V 头、PD 充电头与常见手机快充头（保持 5 V 不升压）。请避开非标「固定高压假 C 口」适配器（无协商直出 9 V / 12 V 的电源）。
- **断电直通仅支持 SIM1**：USB 断电时，三颗模拟开关改由 CPE 的 `CPE_VSIM` 经肖特基二极管供电，默认直通 SIM1（J3）。3.0 V 卡供电时余量充足；**1.8 V 卡**经二极管压降后供电贴近 FSA2567 的 1.65 V 下限，断电直通不保证兼容所有设备，需实机测试。建议把最稳妥的主力卡插在 **SIM1**。
- **复位瞬切 SIM1**：主控 ESP32-C3 复位期间（约 50–200 ms）GPIO 呈高阻态，通路会瞬时回到 SIM1；若复位前正在使用 SIM2–SIM4，路由器 / CPE 控制端应监控 `/status` 的 `boot_id` 跳变并在链路异常时补做一次射频复位重认卡。
- **严禁模组在线热切**：自动或远程切卡必须按「关射频 → 等待 2–3 秒 → 切卡 → 开射频 → 验网 → 确认」执行，避免在模组持续通信时拨动选通开关。
- **FPC 延长排线**：板底边缘 J2 焊盘（`VSIM / RST / CLK / GND / VPP / DAT`）可直焊 FPC 延长线插进 CPE 卡槽。单层 FPC 厚度约 0.32 mm，插入 Nano SIM 卡槽前需在金手指背面粘贴均匀补强至约 0.67 mm 再插紧；焊前逐脚核对线序，详见 [docs/hardware.md](docs/hardware.md#4-j2-线序与-nano-sim-触点对应)。

## 说明

本仓库不提供 Gerber 与 EDA 源工程文件。拿到成品板后刷入 `firmware/` 编译出的固件（或 Release 预编译固件）即可使用；拿到空板可依据 [docs/BOM.md](docs/BOM.md) 与预览图焊接装配。

## 文档导航

| 文档 | 内容 |
| --- | --- |
| [docs/hardware.md](docs/hardware.md) | 硬件概览、电源与断电直通原理、J2 线序、FPC 焊接与按键 LED |
| [docs/BOM.md](docs/BOM.md) | 19 种料 / 51 位号物料清单与贴装极性核对 |
| [firmware/README.md](firmware/README.md) | 固件首次配网、引脚真值表、HTTP / 串口协议、编译烧录与 OTA |
| [examples/python-cli/](examples/python-cli/README.md) | Python 3 控制 CLI 与安全切卡示例 |
| [examples/openwrt-cpe/](examples/openwrt-cpe/README.md) | OpenWrt / Linux CPE Lua 编排与断网看门狗示例 |
| [AGENTS.md](AGENTS.md) | 面向 AI Coding Agent 的单文件工程参考手册 |

## License

MIT，见 [LICENSE](LICENSE)。
