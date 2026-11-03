"""Opt-in hardware test: temporarily save a nonexistent SSID, then restore Wi-Fi.
Supply the original SSID/password through WIFI_TEST_SSID / WIFI_TEST_PASSWORD.
Normal image: --failures 3. Opt-in wifi_policy_component: --policy-test.
Never prints or saves the password. UART status remains usable during failures.
"""
import argparse
import os
import time
from device_test import Device


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--port', default='/dev/ttyACM0')
    parser.add_argument('--policy-test', action='store_true')
    args = parser.parse_args()
    credentials = {'ssid': os.environ['WIFI_TEST_SSID'], 'password': os.environ['WIFI_TEST_PASSWORD']}
    device = Device(args.port)
    try:
        time.sleep(3)
        original = device.status()['network']
        assert original['max_failures'] == (2 if args.policy_test else 3), original
        device.config({'wifi': {'ssid': 'MakerHub-Test-No-Such-AP-7291', 'password': 'test-only-7291'}})
        observed = set()
        deadline = time.monotonic() + 100
        while time.monotonic() < deadline:
            network = device.status()['network']
            observed.add((network['connection_state'], network['failures']))
            if network['mode'] == 'softap' and network['state'] == 'connected':
                assert network['ip'] == '192.168.4.1'
                assert network['failures'] == (2 if args.policy_test else 3), network
                break
            time.sleep(.25)
        else:
            raise AssertionError(('No fallback', observed))
        if args.policy_test:
            assert (3, 2) in observed, observed
        print('PASS: retry budget, status available offline, ' + ('disabled fallback then runtime enabling' if args.policy_test else 'default SoftAP fallback'))
    finally:
        try:
            device.config({'wifi': credentials})
            deadline = time.monotonic() + 45
            while time.monotonic() < deadline:
                network = device.status()['network']
                if network['state'] == 'connected' and network['mode'] == 'sta':
                    assert network['ssid'] == credentials['ssid'] and network['failures'] == 0
                    print('PASS: credentials restored, SoftAP -> STA, failure counter reset, IP=' + network['ip'])
                    break
                time.sleep(.25)
            else:
                raise AssertionError('Saved original credentials; STA recovery not observed')
        finally:
            device.serial.close()


if __name__ == '__main__':
    main()
