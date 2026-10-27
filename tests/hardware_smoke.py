"""Reset the board, collect boot/RAD60 logs and check runtime health."""
import argparse
import re
import time
from pathlib import Path
import serial


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--port', default='/dev/ttyACM0')
    parser.add_argument('--seconds', type=float, default=30)
    parser.add_argument('--log', default='build/hardware-smoke.log')
    parser.add_argument('--require-target', action='store_true')
    parser.add_argument('--radar-baud', type=int, default=115200)
    args = parser.parse_args()
    if args.seconds < 15:
        parser.error('--seconds must be at least 15')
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
    assert not re.search(r'Guru Meditation|panic|stack overflow|watchdog|abort\(\)', output, re.I), 'Runtime fault'
    assert 'RGBW ready: RS-port3 GPIO13, 8 LEDs' in output, 'RGBW startup missing'
    assert f'RAD60 initialized: RS-port1 TX=GPIO15 RX=GPIO16 UART1 {args.radar_baud}' in output, 'RAD60 startup missing'
    samples = re.findall(r'RAD60 sample: uptime_ms=(\d+) result=(\S+) comm_ok=(\d) detected=(\d) targets=(\d)', output)
    assert samples, 'No radar samples'
    ready_after = int(samples[0][0]) + 6000
    samples = [s for s in samples if int(s[0]) >= ready_after]
    assert len(samples) >= 5, 'Insufficient post-startup radar samples'
    assert all(s[1] == 'ESP_OK' and s[2] == '1' for s in samples), samples
    if args.require_target:
        assert any(s[3] == '1' and int(s[4]) > 0 for s in samples), 'No detected target'
        assert 'RAD60 target:' in output
    print(f'PASS: RGBW startup, RAD60 startup, {len(samples)} healthy radar samples; log: {path}')


if __name__ == '__main__':
    main()
