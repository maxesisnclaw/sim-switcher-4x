#!/usr/bin/env python3
"""SIM Switcher 4X 宿主侧控制工具（纯 Python 3 标准库，HTTP 模式）。

用法示例见同目录 README.md。完整协议见仓库根目录 AGENTS.md。

环境变量：
  SIM_SWITCHER_URL    板子地址，如 http://192.168.1.100（可用 --url 覆盖）
  SIM_SWITCHER_TOKEN  HTTP Token（可用 --token 覆盖）

串口模式（--serial /dev/ttyACM0）需要第三方库 pyserial；缺失时程序会
友好地提示安装方法，而不会直接崩溃。
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import time
import urllib.error
import urllib.request


# --------------------------------------------------------------------------- #
# HTTP 客户端
# --------------------------------------------------------------------------- #
class HttpClient:
    def __init__(self, base_url: str, token: str, timeout: float = 10.0):
        self.base_url = base_url.rstrip("/")
        self.token = token
        self.timeout = timeout

    def request_json(self, method: str, path: str, body=None):
        data = None
        headers = {"Accept": "application/json"}
        if self.token:
            headers["X-Token"] = self.token
        if body is not None:
            data = json.dumps(body).encode("utf-8")
            headers["Content-Type"] = "application/json"
        req = urllib.request.Request(
            self.base_url + path, data=data, headers=headers, method=method
        )
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as resp:
                raw = resp.read().decode("utf-8", "replace")
                return json.loads(raw) if raw.strip() else {}
        except urllib.error.HTTPError as exc:
            raw = exc.read().decode("utf-8", "replace")
            try:
                detail = json.loads(raw)
            except json.JSONDecodeError:
                detail = {"ok": False, "error": raw.strip() or str(exc)}
            raise SystemExit(f"HTTP {exc.code} {path}: {detail.get('error', detail)}")
        except urllib.error.URLError as exc:
            raise SystemExit(f"连不上板子 {self.base_url}{path}: {exc.reason}（先确认已配网且在同一局域网）")

    def upload_ota(self, fw_path: str):
        with open(fw_path, "rb") as fh:
            data = fh.read()
        headers = {"Content-Type": "application/octet-stream"}
        if self.token:
            headers["X-Token"] = self.token
        req = urllib.request.Request(
            self.base_url + "/ota", data=data, headers=headers, method="POST"
        )
        try:
            with urllib.request.urlopen(req, timeout=120) as resp:
                raw = resp.read().decode("utf-8", "replace")
                return json.loads(raw) if raw.strip() else {}
        except urllib.error.HTTPError as exc:
            raise SystemExit(f"OTA 被拒 HTTP {exc.code}: {exc.read().decode('utf-8', 'replace')}")
        except urllib.error.URLError as exc:
            raise SystemExit(f"OTA 上传失败，连不上板子: {exc.reason}")


# --------------------------------------------------------------------------- #
# 串口客户端（可选，依赖 pyserial）
# --------------------------------------------------------------------------- #
class SerialClient:
    def __init__(self, port: str, baud: int = 115200):
        try:
            import serial  # type: ignore
        except ImportError:
            raise SystemExit(
                "串口模式需要 pyserial：请先 `pip install pyserial`，"
                "或改用 HTTP 模式（--url）。"
            )
        self.ser = serial.Serial(port, baud, timeout=5)

    def command(self, line: str):
        self.ser.write((line + "\n").encode("utf-8"))
        raw = self.ser.readline().decode("utf-8", "replace").strip()
        if not raw:
            raise SystemExit(f"串口无响应: {line!r}")
        try:
            return json.loads(raw)
        except json.JSONDecodeError:
            raise SystemExit(f"串口返回非 JSON: {raw!r}")

    def close(self):
        self.ser.close()


# --------------------------------------------------------------------------- #
# 模组钩子（safe-switch 用；全部由宿主侧提供命令字符串）
# --------------------------------------------------------------------------- #
def run_hook(name: str, cmd: str | None) -> None:
    if not cmd:
        return
    print(f"[{name}] $ {cmd}", file=sys.stderr)
    result = subprocess.run(cmd, shell=True)
    if result.returncode != 0:
        raise SystemExit(f"钩子 {name} 失败（退出码 {result.returncode}）: {cmd}")


def probe_network(cmd: str | None) -> bool:
    """执行宿主提供的探活命令；返回退出码是否为 0。未提供时返回 True。"""
    if not cmd:
        return True
    print(f"[probe] $ {cmd}", file=sys.stderr)
    return subprocess.run(cmd, shell=True).returncode == 0


# --------------------------------------------------------------------------- #
# 子命令实现（client 既可是 HttpClient 也可是 SerialClient，
# 这里用鸭子类型适配：HTTP 走 request_json，串口走 command 拼字符串）
# --------------------------------------------------------------------------- #
def is_serial(client) -> bool:
    return isinstance(client, SerialClient)


def cmd_status(client) -> dict:
    if is_serial(client):
        return client.command("status")
    return client.request_json("GET", "/status")


def cmd_select(client, slot: int, timeout_s: int, force: bool) -> dict:
    if is_serial(client):
        line = f"select {slot} {timeout_s}" + (" force" if force else "")
        return client.command(line)
    return client.request_json(
        "POST", "/select",
        {"slot": slot, "confirm_timeout_s": timeout_s, "force": force},
    )


def cmd_confirm(client) -> dict:
    if is_serial(client):
        return client.command("confirm")
    return client.request_json("POST", "/confirm", {})


def cmd_rollback(client) -> dict:
    if is_serial(client):
        return client.command("rollback")
    return client.request_json("POST", "/rollback", {})


def cmd_safe_switch(client, args) -> dict:
    """安全切卡：停射频 -> 等待 -> select -> 恢复射频 -> 验网 -> confirm。

    失败验网自动 rollback；切卡全程不依赖本工具的假定，模组控制由
    --modem-off-cmd / --modem-on-cmd / --probe-cmd 钩子提供（见 README）。
    """
    run_hook("modem-off", args.modem_off_cmd)
    time.sleep(args.settle_s)
    try:
        status = cmd_select(client, args.slot, args.timeout, args.force)
    except SystemExit:
        # select 本身失败时也要把射频恢复回去，避免模组停在关射频状态
        try:
            run_hook("modem-on", args.modem_on_cmd)
        finally:
            raise
    run_hook("modem-on", args.modem_on_cmd)
    for attempt in range(1, args.probe_tries + 1):
        if probe_network(args.probe_cmd):
            return cmd_confirm(client)
        print(f"验网失败（第 {attempt}/{args.probe_tries} 次），等待重试…", file=sys.stderr)
        time.sleep(5)
    print("验网始终失败，回滚到 fallback 槽位…", file=sys.stderr)
    run_hook("modem-off", args.modem_off_cmd)
    time.sleep(args.settle_s)
    rolled = cmd_rollback(client)
    run_hook("modem-on", args.modem_on_cmd)
    raise SystemExit(f"safe-switch 验网失败已回滚。当前状态: {json.dumps(rolled, ensure_ascii=False)}")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="sim_switcher_ctl.py",
        description="SIM Switcher 4X 控制工具（HTTP 或 USB 串口）",
    )
    parser.add_argument("--url", default=os.environ.get("SIM_SWITCHER_URL", ""),
                        help="板子地址，如 http://192.168.1.100（或环境变量 SIM_SWITCHER_URL）")
    parser.add_argument("--token", default=os.environ.get("SIM_SWITCHER_TOKEN", ""),
                        help="HTTP Token（或环境变量 SIM_SWITCHER_TOKEN）")
    parser.add_argument("--serial", default="",
                        help="串口设备路径，如 /dev/ttyACM0（需 pyserial）；设置后忽略 --url")
    parser.add_argument("--baud", type=int, default=115200, help="串口波特率（默认 115200）")
    sub = parser.add_subparsers(dest="command", required=True)

    sub.add_parser("status", help="查看板子状态 JSON")

    p = sub.add_parser("select", help="切卡（安全模式，带回滚超时）")
    p.add_argument("slot", type=int, choices=[1, 2, 3, 4])
    p.add_argument("--timeout", type=int, default=180,
                   help="confirm 超时秒数，0=立即锁定（默认 180）")
    p.add_argument("--force", action="store_true", help="允许切入未声明 populated 的槽位")

    sub.add_parser("confirm", help="确认当前槽位（锁定）")
    sub.add_parser("rollback", help="立即回滚到 fallback 槽位")

    p = sub.add_parser("safe-switch",
                       help="完整安全切卡：停射频→select→恢复射频→验网→confirm，失败自动回滚")
    p.add_argument("slot", type=int, choices=[1, 2, 3, 4])
    p.add_argument("--timeout", type=int, default=180)
    p.add_argument("--force", action="store_true")
    p.add_argument("--modem-off-cmd", default="",
                   help='关射频/断 SIM 供电的命令，如 "usbreset 1-2; some-at-cmd CFUN=0"')
    p.add_argument("--modem-on-cmd", default="",
                   help='恢复射频的命令，如 "some-at-cmd CFUN=1"')
    p.add_argument("--probe-cmd", default="",
                   help='验网命令，退出码 0 表示已联网，如 "ping -c2 -W3 223.5.5.5"')
    p.add_argument("--settle-s", type=float, default=3.0,
                   help="关射频后等待秒数再切卡（默认 3）")
    p.add_argument("--probe-tries", type=int, default=6,
                   help="验网重试次数（默认 6，每次间隔 5 秒）")

    p = sub.add_parser("populated", help="声明已插卡槽位，如 populated 1,2")
    p.add_argument("slots", help="逗号分隔的槽位列表，如 1,2")

    p = sub.add_parser("brightness", help="设置 LED 亮度 0-100")
    p.add_argument("value", type=int)

    p = sub.add_parser("config", help="批量写配置（populated/brightness/token/wifi）")
    p.add_argument("--populated", default="", help="如 1,2")
    p.add_argument("--brightness", type=int, default=None)
    p.add_argument("--ssid", default="", help="Wi-Fi SSID（须与 --pass 成对）")
    p.add_argument("--pass", dest="password", default="", help="Wi-Fi 密码")
    p.add_argument("--new-token", default="", help="新的 HTTP Token（≥8 字符）")

    p = sub.add_parser("ota", help="上传 sim_switcher.bin 走无线 OTA（仅 HTTP 模式）")
    p.add_argument("firmware", help="sim_switcher.bin 路径")
    return parser


def main(argv=None) -> int:
    args = build_parser().parse_args(argv)

    serial_client = None
    if args.serial:
        if args.command == "ota":
            raise SystemExit("OTA 只能走 HTTP 模式，不能走串口（串口只做带外命令）")
        client = SerialClient(args.serial, args.baud)
        serial_client = client
    else:
        if not args.url:
            raise SystemExit("请用 --url 或环境变量 SIM_SWITCHER_URL 指定板子地址（或 --serial 走串口）")
        client = HttpClient(args.url, args.token)

    try:
        if args.command == "status":
            result = cmd_status(client)
        elif args.command == "select":
            result = cmd_select(client, args.slot, args.timeout, args.force)
        elif args.command == "confirm":
            result = cmd_confirm(client)
        elif args.command == "rollback":
            result = cmd_rollback(client)
        elif args.command == "safe-switch":
            result = cmd_safe_switch(client, args)
        elif args.command == "populated":
            slots = parse_slots(args.slots)
            if is_serial(client):
                result = client.command("populated " + ",".join(str(s) for s in slots))
            else:
                result = client.request_json("POST", "/config", {"populated": slots})
        elif args.command == "brightness":
            if is_serial(client):
                result = client.command(f"brightness {args.value}")
            else:
                result = client.request_json("POST", "/config", {"led_brightness": args.value})
        elif args.command == "config":
            result = do_config(client, args)
        elif args.command == "ota":
            result = client.upload_ota(args.firmware)
            print(json.dumps(result, ensure_ascii=False))
            print("已下发，板子约 0.5 秒后重启进入新分区；稍后用 status 确认 fw_version。", file=sys.stderr)
            return 0
        else:  # pragma: no cover
            result = {}
    finally:
        if serial_client is not None:
            serial_client.close()

    print(json.dumps(result, ensure_ascii=False, indent=2))
    return 0


def parse_slots(text: str) -> list[int]:
    slots = []
    for part in text.split(","):
        part = part.strip()
        if not part:
            continue
        value = int(part)
        if value < 1 or value > 4:
            raise SystemExit(f"槽位必须在 1..4 之间: {part}")
        slots.append(value)
    if not slots:
        raise SystemExit("populated 不能为空")
    return slots


def do_config(client, args) -> dict:
    if is_serial(client):
        # 串口逐条下发，最后一句的返回即完整状态
        result = {}
        if args.populated:
            result = client.command("populated " + ",".join(str(s) for s in parse_slots(args.populated)))
        if args.brightness is not None:
            result = client.command(f"brightness {args.brightness}")
        if args.ssid:
            if not args.password:
                raise SystemExit("--ssid 必须与 --pass 成对")
            if any(c.isspace() for c in args.ssid + args.password):
                raise SystemExit("串口 wifi 命令的 SSID/密码不得含空格")
            result = client.command(f"wifi {args.ssid} {args.password}")
        if args.new_token:
            result = client.command(f"token {args.new_token}")
        return result or cmd_status(client)

    body = {}
    if args.populated:
        body["populated"] = parse_slots(args.populated)
    if args.brightness is not None:
        body["led_brightness"] = args.brightness
    if args.ssid or args.password:
        if not (args.ssid and args.password):
            raise SystemExit("--ssid 与 --pass 必须成对提供")
        body["wifi_ssid"] = args.ssid
        body["wifi_pass"] = args.password
    if args.new_token:
        body["api_token"] = args.new_token
    if not body:
        raise SystemExit("config 没有任何要写的字段（用 --populated/--brightness/--ssid/--new-token）")
    return client.request_json("POST", "/config", body)


if __name__ == "__main__":
    sys.exit(main())
