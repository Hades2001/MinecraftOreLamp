"""Live-device HTTP checks; restores the original light settings on exit."""
import argparse
import json
from urllib.request import urlopen
from urllib.error import HTTPError
from urllib.parse import urlencode


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--url',required=True,help='e.g. http://192.168.4.1')
    base = parser.parse_args().url.rstrip('/')

    def request(path):
        with urlopen(base + path, timeout=5) as response:
            return response.read(), response.headers

    def state():
        body, headers = request('/api/state')
        assert 'no-store' in headers['Cache-Control']
        return json.loads(body)

    def set_state(value):
        value = {k: int(v) if isinstance(v, bool) else v for k,v in value.items()}
        body, _ = request('/api/color?' + urlencode(value))
        return json.loads(body)

    original = state()
    try:
        html, headers = request('/')
        assert 'text/html' in headers['Content-Type'] and 'Light up your block world'.encode() in html
        assert state() == original
        for name in ('diamond','redstone','iron','gold'):
            png, headers = request(f'/{name}.png')
            assert png.startswith(b'\x89PNG\r\n\x1a\n')
            assert headers['Content-Type'] == 'image/png'
        for color in [(0,255,255,0),(255,0,0,0),(0,0,0,255),(255,136,0,0)]:
            desired = dict(zip(('r','g','b','w'),color),brightness=37,power=True)
            assert set_state(desired) == desired
            assert state() == desired
        # Exercise each physical channel independently and brightness boundaries.
        for color in [(255,0,0,0),(0,255,0,0),(0,0,255,0),(0,0,0,255)]:
            for brightness in (0,1,50,100):
                desired = dict(zip(('r','g','b','w'),color),brightness=brightness,power=True)
                assert set_state(desired) == desired
                assert state() == desired
        desired = dict(desired, brightness=37)
        assert set_state(desired) == desired
        off = dict(desired,power=False)
        assert set_state(off) == off
        assert state() == off
        assert set_state(desired) == desired
        # Invalid writes must neither succeed nor change any channel.
        invalid = ['', '?r=1&g=2&b=3', '?r=-1&g=2&b=3&w=0',
                   '?r=256&g=2&b=3&w=0', '?r=abc&g=2&b=3&w=0',
                   '?r=1.5&g=2&b=3&w=0', '?r=&g=2&b=3&w=0',
                   '?r=1&g=2&b=3&w=0&brightness=101',
                   '?r=1&g=2&b=3&w=0&power=2',
                   '?r='+('1'*150)+'&g=2&b=3&w=0']
        for query in invalid:
            try:
                request('/api/color'+query)
            except HTTPError as error:
                assert error.code == 400, error.code
            else:
                raise AssertionError(f'Accepted invalid query: {query}')
            assert state() == desired
        # Legacy RGBW requests retain brightness and power.
        result = set_state(dict(r=1,g=2,b=3,w=4))
        assert result == dict(r=1,g=2,b=3,w=4,brightness=37,power=True)
        print('PASS: embedded HTML/images, read-only state, 4 presets, independent RGBW, brightness 0/1/50/100, power, invalid inputs, legacy RGBW')
    finally:
        assert set_state(original) == original
        print('Original light state restored')

if __name__ == '__main__':
    main()
