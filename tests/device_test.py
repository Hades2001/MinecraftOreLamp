"""Hardware UART regression checks; temporarily edits slot1 and restores it.
Usage: python tests/device_test.py --port /dev/ttyACM0
"""
import argparse
from collections import deque
import json
import struct
import sys
import time
from pathlib import Path
import serial
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from uart_test import crc16_modbus


def frame(cmd, payload):
    if not isinstance(payload, bytes):
        payload = json.dumps(payload, ensure_ascii=False, separators=(',', ':')).encode()
    body = bytes([cmd]) + struct.pack('<H', len(payload)) + payload
    return b'\xaa\x55' + body + struct.pack('<H', crc16_modbus(body))


class Device:
    def __init__(self, port):
        self.serial = serial.Serial(port, 115200, timeout=.15)
        self.serial.dtr = False
        self.serial.rts = False
        self.seq = 200

    def receive(self, kind, seq, timeout=5):
        deadline = time.monotonic() + timeout
        recent = deque(maxlen=5)
        while time.monotonic() < deadline:
            line = self.serial.readline().decode(errors='replace')
            if 'Guru Meditation' in line or 'panic' in line.lower() or 'stack overflow' in line.lower():
                raise AssertionError(line)
            if line.strip(): recent.append(line)
            start = line.find('{')
            if start < 0:
                continue
            try:
                obj = json.loads(line[start:])
            except ValueError:
                continue
            if obj.get('msg_type') == kind and obj.get('seq') == seq:
                return obj
        raise AssertionError(f'Timeout waiting for {kind}, seq {seq}: {list(recent)!r}')

    def status(self, prefix=b''):
        self.seq += 1
        self.serial.write(prefix + frame(2, {'seq':self.seq}))
        return self.receive('device_status', self.seq)['data']

    def config(self, config, success=True):
        self.seq += 1
        self.serial.write(frame(1, {'seq':self.seq,'config':config}))
        result = self.receive('config_update_ack', self.seq)['result']
        assert (result['status'] == 'ok') == success, result

    def reset(self):
        self.serial.rts = True
        time.sleep(.1)
        self.serial.rts = False
        time.sleep(2)
        self.serial.reset_input_buffer()


def main():
    args = argparse.ArgumentParser()
    args.add_argument('--port', required=True)
    port = args.parse_args().port
    assert crc16_modbus(b'123456789') == 0x4b37
    device = Device(port)
    original = None
    try:
        device.reset()
        initial = device.status()
        original = initial['custom_data']['slot1']
        assert initial['ram']['used'] + initial['ram']['free'] == initial['ram']['total']
        assert initial['cpu'] == {'usage_pct': 0, 'available': False}
        # Noise, overlapping AA headers, invalid CRC, excessive length, unknown command.
        device.status(b'noise\xaa')
        bad = bytearray(frame(2, {'seq':-1})); bad[-1] ^= 0xff
        device.status(bytes(bad))
        device.status(b'\xaa\x55\x02\x01\x04')
        device.status(frame(0x78, b''))
        # A truncated frame must expire rather than swallowing the next request.
        device.serial.write(b'\xaa\x55\x02\xff\x03partial')
        time.sleep(1.2)
        device.status()
        # Arbitrary UART read boundaries.
        device.seq += 1
        packet = frame(2, {'seq': device.seq})
        for byte in packet:
            device.serial.write(bytes([byte])); time.sleep(.003)
        device.receive('device_status', device.seq)
        device.seq += 1
        payload = json.dumps({'seq':device.seq}).encode().ljust(1024,b' ')
        device.serial.write(frame(2,payload))
        device.receive('device_status',device.seq)
        device.serial.write(frame(2,b''))
        device.receive('device_status',0)
        for config in [None, {}, {'wifi':[]}, {'custom_data':{'slot1':1}},
                       {'custom_data':{'slot1':'x'*129}},
                       {'wifi':{'ssid':'x'*33,'password':'12345678'}},
                       {'wifi':{'ssid':'test','password':'short'}},
                       {'wifi':{'ssid':'test','password':'z'*64}}]:
            device.config(config,False)
        for payload in [b'not json',b'{}junk',b'{}\0junk']:
            device.serial.write(frame(1,payload))
            assert device.receive('config_update_ack',0)['result']['status'] == 'error'
        assert device.status()['custom_data']['slot1'] == original
        for value in ['矿石灯 regression', 'x'*128, '']:
            device.config({'custom_data':{'slot1':value}})
            assert device.status()['custom_data']['slot1'] == value
            device.reset()
            assert device.status()['custom_data']['slot1'] == value
        for _ in range(30):
            device.status()
        print('PASS: UART status, CRC rejection, resync, timeout, fragmentation, 1024-byte frame, validation, NVS persistence/clear, 30 repeated queries')
        status = device.status()
        print('Network:',status['network']['state'],status['network']['ip'])
    finally:
        try:
            if original is not None:
                device.config({'custom_data':{'slot1':original}})
                assert device.status()['custom_data']['slot1'] == original
                print('Original slot1 restored')
        finally:
            device.serial.close()

if __name__ == '__main__':
    main()
