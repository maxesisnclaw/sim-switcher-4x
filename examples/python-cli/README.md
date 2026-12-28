# Python CLI 示例

纯 Python 3 标准库实现的宿主侧控制工具（HTTP 模式零依赖；串口模式需可选库 `pyserial`）。完整协议见仓库根目录 [`../../AGENTS.md`](../../AGENTS.md)。

## 快速开始

```bash
# 方式一：环境变量（地址从板子串口 status 里的 ip 字段看）
export SIM_SWITCHER_URL=http://192.168.1.100
export SIM_SWITCHER_TOKEN='<your-token>'

python3 sim_switcher_ctl.py status

# 方式二：命令行参数
python3 sim_switcher_ctl.py --url http://192.168.1.100 --token '<your-token>' status
```

输出是板子状态 JSON（`slot`、`state`、`pending_rollback_in_s`、`confirmed_slot`、`populated`、`boot_id` 等字段语义见 `AGENTS.md` §2.1）。

## 命令速查

```bash
# 只切卡，不关模组射频（调试用；生产请用 safe-switch）
python3 sim_switcher_ctl.py select 2 --timeout 180
python3 sim_switcher_ctl.py select 2 --timeout 0          # 立即锁定

python3 sim_switcher_ctl.py confirm     # 验网成功后锁定
python3 sim_switcher_ctl.py rollback    # 回滚到 fallback 槽位
python3 sim_switcher_ctl.py populated 1,2
python3 sim_switcher_ctl.py brightness 20
python3 sim_switcher_ctl.py config --populated 1,2 --brightness 20
python3 sim_switcher_ctl.py config --ssid MySSID --pass '<wifi-pass>'
python3 sim_switcher_ctl.py config --new-token '<new-token>'

# 无线 OTA（--data-binary 等价：本工具直接 POST 原始 bin）
python3 sim_switcher_ctl.py ota ../../firmware/build/sim_switcher.bin
```

## 安全切卡 safe-switch（推荐给真实 CPE）

```bash
python3 sim_switcher_ctl.py safe-switch 2 --timeout 180 \
  --modem-off-cmd '<你的关射频命令，如 AT+CFUN=0>' \
  --modem-on-cmd  '<你的恢复射频命令，如 AT+CFUN=1>' \
  --probe-cmd     'ping -c 2 -W 3 223.5.5.5'
```

流程：关射频 → 等 3 秒（`--settle-s`）→ `POST /select` → 恢复射频 →验网（失败重试，默认 6 次、每次隔 5 秒）→ 成功 `confirm`；验网始终失败自动关射频、`rollback`、恢复射频。三个 `--*-cmd` 钩子由宿主按自家模组/CPE 的命令填，工具本身不假定任何品牌 AT 细节。

> 只切去激活新卡（如首次入网）时不要用本命令的回滚逻辑硬试：按
> `AGENTS.md` §3.1 传 `--timeout 0` 并暂停自动故障转移。

## 串口模式（带外救援 / 首次配网）

```bash
pip install pyserial   # 仅串口模式需要；缺失时会友好提示
python3 sim_switcher_ctl.py --serial /dev/ttyACM0 status
python3 sim_switcher_ctl.py --serial /dev/ttyACM0 config --ssid MySSID --pass '<wifi-pass>'
```

串口模式无鉴权、波特率默认 115200；`ota` 子命令不支持串口（请走 HTTP）。设备路径按系统枚举：Linux 多为 `/dev/ttyACM0`，macOS 多为`/dev/tty.usbmodem*`，Windows 为 `COMx`。

## 集成到你自己的脚本

```python
import sim_switcher_ctl as ctl

client = ctl.HttpClient("http://192.168.1.100", token="...")  # 或读环境变量自拼
status = ctl.cmd_status(client)
if status["state"] == "pending_confirm":
    ctl.cmd_rollback(client)
```

`HttpClient.request_json(method, path, body)` 与 `upload_ota(path)` 是通用出口；错误时会打印板子返回的 `error` 并以非零码退出，不吞异常。上线自动切卡前，请先在目标 CPE 上配合实板手动验证 `safe-switch` 的三个钩子命令与超时参数。
