#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
RootMaker ore-lamp UART test script (v2)

功能：
1. 每隔 2 秒通过串口发送 status_request（PC -> 设备，带帧头 + CRC16）
2. 可选：启动时下发 config_update（WiFi + 3 组 Custom Data）
3. 持续接收设备返回的 JSON 行（device_status / config_update_ack 等），解析并打印

用法示例：
    # 仅循环查询状态（每 2 秒一次）
    python uart_test.py --port COM3

    # 下发 WiFi 配置 + 自定义数据，然后开始循环查询
    python uart_test.py --port COM3 \
        --set-config \
        --wifi-ssid MyHomeWiFi \
        --wifi-pass MySecretPwd123 \
        --slot1 foo --slot2 bar --slot3 baz
"""

import argparse
import json
import sys
import time

import serial


# ---------------- CRC16(Modbus) ----------------

def crc16_modbus(data: bytes) -> int:
    """
    CRC-16/Modbus:
    poly 0xA001, init 0xFFFF, reflect in/out, no xorout
    结果以小端方式发送。
    """
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            if crc & 0x0001:
                crc >>= 1
                crc ^= 0xA001
            else:
                crc >>= 1
    return crc & 0xFFFF


# ---------------- 帧构造（PC -> 设备） ----------------

def build_status_request_frame(seq: int = 1) -> bytes:
    """
    构造 status_request 请求帧：
    HEADER(AA 55) + CMD(0x02) + LENGTH(2B LE) + DATA(JSON utf-8) + CRC16(2B LE)

    JSON 格式：
    {"ver":1,"msg_type":"status_request","seq":<seq>}
    """
    header = bytes([0xAA, 0x55])
    cmd = 0x02

    payload_dict = {
        "ver": 1,
        "msg_type": "status_request",
        "seq": seq,
    }
    # 紧凑 JSON，避免无意义空格影响长度和 CRC
    json_str = json.dumps(payload_dict, separators=(',', ':'))
    payload = json_str.encode("utf-8")

    length = len(payload)
    if length > 1024:
        raise ValueError("Payload exceeds device limit of 1024 bytes")

    length_le = bytes([length & 0xFF, (length >> 8) & 0xFF])

    # CRC 计算范围：CMD + LENGTH(2B) + DATA
    crc_input = bytes([cmd]) + length_le + payload
    crc_val = crc16_modbus(crc_input)
    crc_le = bytes([crc_val & 0xFF, (crc_val >> 8) & 0xFF])

    frame = header + bytes([cmd]) + length_le + payload + crc_le
    return frame


def build_config_update_frame(
    seq: int,
    wifi_ssid: str,
    wifi_pass: str,
    slot1: str | None = None,
    slot2: str | None = None,
    slot3: str | None = None,
) -> bytes:
    """
    构造 config_update 配置帧（CMD=0x01）：

    JSON 格式：
    {
      "ver":1,
      "msg_type":"config_update",
      "seq":<seq>,
      "timestamp":<unix_time>,
      "config":{
        "wifi":{"ssid":"...","password":"..."},
        "custom_data":{"slot1":"...","slot2":"...","slot3":"..."}
      }
    }
    """
    header = bytes([0xAA, 0x55])
    cmd = 0x01

    custom_data = {}
    if slot1 is not None:
        custom_data["slot1"] = slot1
    if slot2 is not None:
        custom_data["slot2"] = slot2
    if slot3 is not None:
        custom_data["slot3"] = slot3

    payload_dict = {
        "ver": 1,
        "msg_type": "config_update",
        "seq": seq,
        "timestamp": int(time.time()),
        "config": {
            "wifi": {
                "ssid": wifi_ssid,
                "password": wifi_pass,
            },
            "custom_data": custom_data,
        }
    }

    json_str = json.dumps(payload_dict, separators=(',', ':'))
    payload = json_str.encode("utf-8")

    length = len(payload)
    if length > 1024:
        raise ValueError("Payload exceeds device limit of 1024 bytes")

    length_le = bytes([length & 0xFF, (length >> 8) & 0xFF])

    crc_input = bytes([cmd]) + length_le + payload
    crc_val = crc16_modbus(crc_input)
    crc_le = bytes([crc_val & 0xFF, (crc_val >> 8) & 0xFF])

    frame = header + bytes([cmd]) + length_le + payload + crc_le
    return frame


# ---------------- JSON 行解析（设备 -> PC） ----------------

def handle_device_json_line(line: str) -> None:
    """
    处理设备返回的一行 JSON 文本（不含换行）
    """
    line = line.strip()
    if not line:
        return

    try:
        obj = json.loads(line)
    except json.JSONDecodeError as e:
        print(f"[WARN] Invalid JSON: {e} | raw={line!r}")
        return

    msg_type = obj.get("msg_type")
    if msg_type == "device_status":
        print_device_status(obj)
    elif msg_type == "config_update_ack":
        print("[INFO] config_update_ack:")
        print(json.dumps(obj, indent=2, ensure_ascii=False))
    else:
        print(f"[INFO] other message (msg_type={msg_type}):")
        print(json.dumps(obj, indent=2, ensure_ascii=False))


def print_device_status(obj: dict) -> None:
    """
    以较友好的方式打印 device_status 内容
    """
    seq = obj.get("seq")
    data = obj.get("data", {})
    ram = data.get("ram", {})
    psram = data.get("psram", {})
    cpu = data.get("cpu", {})
    net = data.get("network", {})

    print("========= DEVICE STATUS =========")
    print(f"seq: {seq}")

    # RAM
    print("RAM:")
    print(f"  total: {ram.get('total')} {ram.get('unit', '')}")
    print(f"  free : {ram.get('free')} {ram.get('unit', '')}")
    print(f"  used : {ram.get('used')} {ram.get('unit', '')}")

    # PSRAM
    print("PSRAM:")
    print(f"  total: {psram.get('total')} {psram.get('unit', '')}")
    print(f"  free : {psram.get('free')} {psram.get('unit', '')}")
    print(f"  used : {psram.get('used')} {psram.get('unit', '')}")

    # CPU
    print("CPU:")
    print(f"  usage_pct: {cpu.get('usage_pct')}")

    # Network
    print("Network:")
    print(f"  state: {net.get('state')}")
    print(f"  ip   : {net.get('ip')}")
    print(f"  ssid : {net.get('ssid')}")

    scan_list = net.get("scan_list", [])
    if scan_list:
        print("  WiFi scan_list:")
        for ap in scan_list:
            ssid = ap.get("ssid", "")
            rssi = ap.get("rssi", "")
            print(f"    - ssid={ssid!r}, rssi={rssi}")
    else:
        print("  WiFi scan_list: (empty)")

    print("=================================\n")


# ---------------- 串口主逻辑 ----------------

def main():
    parser = argparse.ArgumentParser(
        description="RootMaker UART test: periodic status_request and optional config_update")
    parser.add_argument(
        "--port", required=True,
        help="Serial port name, e.g. COM3 or /dev/ttyUSB0")
    parser.add_argument(
        "--baud", type=int, default=115200,
        help="Baud rate (default: 115200)")
    parser.add_argument(
        "--seq", type=int, default=1,
        help="Initial sequence number (default: 1)")
    parser.add_argument(
        "--status-interval", type=float, default=2.0,
        help="Interval (seconds) between status_request (default: 2.0)")
    # 配置下发相关参数
    parser.add_argument(
        "--set-config", action="store_true",
        help="Send config_update once at startup")
    parser.add_argument(
        "--wifi-ssid", type=str, default=None,
        help="WiFi SSID for config_update")
    parser.add_argument(
        "--wifi-pass", type=str, default=None,
        help="WiFi password for config_update")
    parser.add_argument(
        "--slot1", type=str, default=None,
        help="Custom data slot1")
    parser.add_argument(
        "--slot2", type=str, default=None,
        help="Custom data slot2")
    parser.add_argument(
        "--slot3", type=str, default=None,
        help="Custom data slot3")

    args = parser.parse_args()

    try:
        ser = serial.Serial(
            port=args.port,
            baudrate=args.baud,
            bytesize=serial.EIGHTBITS,
            parity=serial.PARITY_NONE,
            stopbits=serial.STOPBITS_ONE,
            timeout=0.2,  # 读一次的超时，整体循环自己控制
        )
    except serial.SerialException as e:
        print(f"[ERROR] open serial failed: {e}")
        sys.exit(1)

    ser.dtr = False
    ser.rts = False

    print(f"[INFO] Opened serial port {args.port} @ {args.baud}bps")

    seq = args.seq

    # -------- 可选：启动时下发 config_update --------
    if args.set_config:
        if not args.wifi_ssid or args.wifi_pass is None:
            print("[ERROR] --set-config 需要同时指定 --wifi-ssid 和 --wifi-pass")
            ser.close()
            sys.exit(1)

        cfg_frame = build_config_update_frame(
            seq=seq,
            wifi_ssid=args.wifi_ssid,
            wifi_pass=args.wifi_pass,
            slot1=args.slot1,
            slot2=args.slot2,
            slot3=args.slot3,
        )
        print(f"[INFO] Sending config_update ({len(cfg_frame)} bytes; credentials omitted)")
        ser.write(cfg_frame)
        ser.flush()
        seq += 1

        # 简单等几秒，尝试接收一次 config_update_ack
        print("[INFO] Waiting up to 5s for config_update_ack...")
        end_wait = time.time() + 5.0
        while time.time() < end_wait:
            line_bytes = ser.readline()
            if not line_bytes:
                continue
            line_str = line_bytes.decode("utf-8", errors="ignore").strip()
            if not line_str:
                continue
            print(f"[DEBUG] RX line (during config_update): {line_str}")
            handle_device_json_line(line_str)
        print("[INFO] Config update phase finished.\n")

    # -------- 周期性发送 status_request + 实时接收 JSON --------
    print(f"[INFO] Start periodic status_request every {args.status_interval} seconds.")
    last_status_send = 0.0

    try:
        while True:
            now = time.time()

            # 到了间隔时间，就发一帧 status_request
            if now - last_status_send >= args.status_interval:
                frame = build_status_request_frame(seq=seq)
                seq += 1
                last_status_send = now

                print("[INFO] Send status_request frame (hex):",
                      " ".join(f"{b:02X}" for b in frame))
                ser.write(frame)
                ser.flush()

            # 读一行（设备->PC JSON），如果有就解析
            line_bytes = ser.readline()
            if line_bytes:
                try:
                    line_str = line_bytes.decode("utf-8", errors="ignore").strip()
                except UnicodeDecodeError:
                    print("[WARN] Can't decode line as UTF-8")
                    continue

                if not line_str:
                    continue

                print(f"[DEBUG] RX line: {line_str}")
                handle_device_json_line(line_str)

            # 防止 CPU 忙轮询，稍微睡一下
            time.sleep(0.01)

    except KeyboardInterrupt:
        print("\n[INFO] Interrupted by user.")
    finally:
        ser.close()
        print("[INFO] Serial port closed.")


if __name__ == "__main__":
    main()
