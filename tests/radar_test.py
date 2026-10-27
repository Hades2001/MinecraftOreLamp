"""Live RAD60 snapshots: check communication and optionally require a target.

The component snapshot is cached; sample changes are not UART frame counts.
"""
import argparse
import json
import time
from urllib.request import urlopen


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--url', required=True)
    parser.add_argument('--seconds', type=float, default=30)
    parser.add_argument('--require-target', action='store_true')
    args = parser.parse_args()
    if args.seconds < 10:
        parser.error('--seconds must be at least 10')
    deadline = time.monotonic() + args.seconds
    samples = 0
    detected = 0
    signatures = set()
    first_frames = None
    last_frames = 0
    frame_indices = set()
    while time.monotonic() < deadline:
        with urlopen(args.url.rstrip('/') + '/api/radar', timeout=5) as response:
            assert 'no-store' in response.headers['Cache-Control']
            data = json.load(response)
        assert isinstance(data['comm_ok'], bool)
        assert isinstance(data['detected'], bool)
        assert 0 <= data['target_count'] <= 3
        assert len(data['targets']) == data['target_count']
        assert data['detected'] == (data['target_count'] > 0)
        # Skip startup and network settling; require fresh decoded data thereafter.
        if data['uptime_ms'] >= 6000:
            assert data['comm_ok'], data
            assert data['detection_valid'], data
            assert data['age_ms'] <= 1500, data
            assert data['source'] in (0, 3, 5, 10, 48), data
            assert data['invalid_payloads'] == 0, data
            last_frames = data['detection_frames']
            if first_frames is None:
                first_frames = last_frames
            if data['frame_index'] is not None:
                frame_indices.add(data['frame_index'])
            samples += 1
            detected += int(data['detected'])
            for target in data['targets']:
                assert 0 <= target['id'] <= 255
                assert 0 <= target['range_mm'] <= 65535
                assert target['range_cm'] == target['range_mm'] / 10
                assert -32768 <= target['angle_deg'] <= 32767
                if data['source'] != 10:
                    assert target['velocity_cm_s'] is None, 'HCI V1.0 velocity is reserved'
                else:
                    assert isinstance(target['velocity_cm_s'], int)
                signatures.add(tuple(sorted(target.items())))
            print(json.dumps(data), flush=True)
        time.sleep(.5)
    assert samples >= 5, f'Not enough post-startup samples: {samples}'
    assert first_frames is not None and last_frames > first_frames, 'Detection frames stopped updating'
    if frame_indices:
        assert len(frame_indices) > 1, 'Radar frame index stopped updating'
    print(f'PASS: communication, {samples} fresh snapshots, {last_frames-first_frames} new detection frames, '
          f'{len(frame_indices)} distinct sensor frame indices', flush=True)
    if args.require_target:
        assert detected > 0, 'Communication works but no target was observed'
    if detected:
        print(f'PASS: detection, {detected} snapshots with targets, '
              f'{len(signatures)} distinct target snapshots')
    else:
        print('NOT VERIFIED: target detection (no target observed)')


if __name__ == '__main__':
    main()
