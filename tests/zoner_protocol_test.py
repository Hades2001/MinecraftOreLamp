"""Strict JSON-line status contract from doucment/串口物理层约定.md.
Optionally validate using the deployed Zoner webpack bundle (--bundle).
No configuration is changed. Uses real UART responses, not a mock device.
"""
import argparse
import json
import math
import time
from pathlib import Path
from device_test import Device, frame


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--port', default='/dev/ttyACM0')
    parser.add_argument('--bundle', type=Path)
    args = parser.parse_args()
    device = Device(args.port)
    statuses = []
    try:
        time.sleep(2)
        for seq in range(900, 920):
            device.serial.write(frame(2, {'ver': 1, 'msg_type': 'status_request', 'timestamp': int(time.time()), 'seq': seq}))
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                line = device.serial.readline()
                try:
                    response = json.loads(line)  # Reject logs prepended to JSON, exactly like Zoner.
                except (ValueError, UnicodeDecodeError):
                    continue
                if response.get('seq') != seq:
                    continue
                assert line.endswith(b'\n') and response['ver'] == 1 and response['msg_type'] == 'device_status'
                data = response['data']
                for kind in ('ram', 'psram'):
                    memory = data[kind]
                    assert memory['unit'] == 'bytes' and memory['used'] + memory['free'] == memory['total']
                assert data['cpu'] == {'usage_pct': 0, 'available': False}
                network = data['network']
                assert network['state'] in ('connected', 'disconnected', 'disabled')
                assert isinstance(network['ip'], str) and isinstance(network['ssid'], str)
                assert isinstance(network['scan_list'], list)
                assert all(isinstance(ap['ssid'], str) and math.isfinite(ap['rssi']) for ap in network['scan_list'])
                statuses.append(data)
                break
            else:
                raise AssertionError('Missing intact JSON status line')
    finally:
        device.serial.close()
    if args.bundle:
        # Execute only the deployed pure protocol module; other webpack factories
        # are captured but not run. Do not vendor the website bundle into this repo.
        from playwright.sync_api import sync_playwright
        import os
        with sync_playwright() as p:
            browser = p.chromium.launch(executable_path=os.environ.get('CHROMIUM_PATH'), args=['--no-sandbox'])
            page = browser.new_page()
            page.evaluate('window.webpackChunk_N_E=[]')
            page.evaluate(args.bundle.read_text())
            result = page.evaluate('''statuses => {
                const factories=window.webpackChunk_N_E.flatMap(chunk=>Object.values(chunk[1]));
                const factory=factories.find(f=>f.toString().includes('status_request') && f.toString().includes('usage_pct'));
                if (!factory) throw Error('Zoner protocol module not found');
                const exports={};
                factory({},exports,{d:(target,defs)=>Object.entries(defs).forEach(([key,get])=>Object.defineProperty(target,key,{get,enumerable:true}))});
                const validator=Object.values(exports).find(f=>f.toString().includes('usage_pct'));
                statuses.forEach(data=>validator(data));
                let rejected=false;
                try { validator({...statuses[0],cpu:{usage_pct:null,available:false}}); } catch { rejected=true; }
                if (!rejected) throw Error('Expected old null CPU to reproduce rejection');
                return statuses.length;
            }''', statuses)
            assert result == 20
            browser.close()
    print('PASS: 20 strict UART JSON status responses, CPU=0; ' + ('deployed Zoner accepts new and rejects old response' if args.bundle else 'document contract checked'))


if __name__ == '__main__':
    main()
