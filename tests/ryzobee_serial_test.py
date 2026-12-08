"""Reset the real board and verify identity, cloud session, and optional self-tests."""
import argparse
from pathlib import Path
import re
import time
import serial


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--port', default='/dev/ttyACM0')
    parser.add_argument('--seconds', type=float, default=65)
    parser.add_argument('--log', default='build/validation/ryzobee-runtime.log')
    parser.add_argument('--selftest', action='store_true')
    parser.add_argument('--require-connected', action='store_true')
    args = parser.parse_args()
    lines = []
    with serial.Serial(args.port, 115200, timeout=.2) as device:
        device.dtr = False
        device.rts = True
        time.sleep(.1)
        device.reset_input_buffer()
        device.rts = False
        deadline = time.monotonic() + args.seconds
        while time.monotonic() < deadline:
            line = device.readline().decode(errors='replace')
            if line:
                lines.append(line)
                print(line, end='', flush=True)
    output = ''.join(lines)
    path = Path(args.log)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(output)
    assert not re.search(r'Guru Meditation|panic|stack overflow|watchdog|abort\(|assert failed', output, re.I), 'Runtime fault'
    assert 'Identity verified:' in output, 'Device identity verification missing'
    assert 'RGBW ready:' in output and 'LIS2DW12 ready:' in output, 'Local peripheral initialization missing'
    assert 'HTTP server started' in output, 'Local UI unavailable'
    if args.selftest:
        assert output.count('ryzobee_test: PASS:') == 3, 'On-device validation failed'
    if args.require_connected:
        assert 'NTP time synced:' in output, 'NTP did not synchronize'
        assert 'MQTT mTLS connected:' in output, 'No authenticated broker connection'
        assert 'Both downlink subscriptions acknowledged' in output, 'Missing QoS 1 subscriptions'
        assert len(re.findall('State queued:', output)) >= 2, 'Missing initial/periodic state'
        assert 'MQTT PUBACK id=' in output, 'State was not acknowledged by broker'
        reasons = re.findall(r'MQTT_MSG_TYPE_PUBACK return code is (\d+)', output)
        assert reasons and all(int(reason) < 128 for reason in reasons), 'Broker rejected a publication'
    print(f'PASS: identity, local peripherals/UI, runtime health'
          f'{", on-device protocol/signature tests" if args.selftest else ""}'
          f'{", NTP/mTLS/subscriptions/heartbeat/PUBACK" if args.require_connected else ""}; {path}')


if __name__ == '__main__':
    main()
