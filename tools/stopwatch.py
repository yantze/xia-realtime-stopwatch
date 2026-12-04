#!/usr/bin/env python3
"""Configure and inspect a xia-realtime StopWatch over USB."""
import argparse
import getpass
import json
from pathlib import Path
import shlex
import sys
import time

import serial
from serial.tools import list_ports


def port_name(given):
    if given:
        return given
    ports = [p.device for p in list_ports.comports() if (p.vid, p.pid) == (0x303A, 0x1001)]
    callouts = [p for p in ports if p.startswith("/dev/cu.")]
    if callouts:
        ports = callouts
    if len(ports) != 1:
        raise ValueError("找不到唯一的 ESP32-S3 USB 设备，请用 --port 指定串口。")
    return ports[0]


def find_reply(device, prefix, seconds=5):
    end = time.monotonic() + seconds
    pending = bytearray()
    while time.monotonic() < end:
        pending.extend(device.read(device.in_waiting or 1))
        while b"\n" in pending:
            line, _, rest = pending.partition(b"\n")
            pending[:] = rest
            text = line.decode("utf-8", "replace").strip()
            if text.startswith(prefix):
                return text
        if len(pending) > 16384:
            pending.clear()
    raise TimeoutError("未收到 StopWatch 回复。请确认新固件已启动且串口没有被占用。")


def credentials(path):
    known = {"DASHSCOPE_API_KEY", "DASHSCOPE_WORKSPACE_ID"}
    values = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        fields = shlex.split(line, comments=True)
        if len(fields) == 2 and fields[0] == "export":
            key, _, value = fields[1].partition("=")
            if key in known:
                values[key] = value
    if not known.issubset(values):
        raise ValueError("凭证文件需要 DASHSCOPE_API_KEY 和 DASHSCOPE_WORKSPACE_ID。")
    return {"key": values["DASHSCOPE_API_KEY"], "workspace": values["DASHSCOPE_WORKSPACE_ID"]}


def configure(device, args):
    payload = credentials(args.credentials.expanduser())
    if not args.reuse_wifi:
        payload["ssid"] = input("2.4 GHz Wi-Fi 名称：").strip()
        payload["password"] = getpass.getpass("Wi-Fi 密码：")
    wire = json.dumps(payload, ensure_ascii=True, separators=(",", ":"))
    if len(wire) > 2000:
        raise ValueError("配置过长。")
    device.write(("xia-config " + wire + "\n").encode())
    answer = find_reply(device, "XIA_CONFIG")
    if answer == "XIA_CONFIG saved":
        print("已保存，StopWatch 将重启并尝试连接百炼。")
    elif answer == "XIA_CONFIG locked":
        raise ValueError("请在 StopWatch 长按 B 三秒，进入配网页后重试。")
    else:
        raise ValueError("设备未保存配置。请检查 Wi-Fi 和百炼凭证。")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port")
    actions = parser.add_subparsers(dest="action", required=True)
    actions.add_parser("status")
    actions.add_parser("audio-test")
    setup = actions.add_parser("configure")
    setup.add_argument("--credentials", type=Path, default=Path("~/.config/xia-realtime/beijing.env"))
    setup.add_argument("--reuse-wifi", action="store_true", help="使用已经保存在设备里的 Wi-Fi")
    args = parser.parse_args()
    connection = serial.Serial(baudrate=115200, timeout=0.2, write_timeout=2)
    connection.port = port_name(args.port)
    connection.dtr = False
    connection.rts = False
    try:
        connection.open()
        connection.reset_input_buffer()
        if args.action == "configure":
            configure(connection, args)
        elif args.action == "status":
            connection.write(b"xia-status\n")
            print(find_reply(connection, "XIA_STATUS"))
        else:
            connection.write(b"xia-audio-test\n")
            state = find_reply(connection, "XIA_AUDIO")
            if state != "XIA_AUDIO started":
                raise ValueError("音频测试需要设备处于未配网或暂停收音的空闲状态。")
            print(find_reply(connection, "XIA_AUDIO blocks=", seconds=8))
    finally:
        connection.close()


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, TimeoutError, serial.SerialException) as exc:
        sys.exit(str(exc))
