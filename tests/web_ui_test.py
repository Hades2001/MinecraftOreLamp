"""Browser regression checks. Requires playwright and its Chromium browser."""
import asyncio
import json
import os
from pathlib import Path
from urllib.parse import parse_qs, urlparse
from playwright.async_api import async_playwright

ROOT = Path(__file__).resolve().parents[1]

async def main():
    state = dict(r=255, g=136, b=0, w=0, brightness=61, power=False)
    writes = []
    errors = []
    fail = False
    async with async_playwright() as p:
        browser = await p.chromium.launch(executable_path=os.environ.get("CHROMIUM_PATH"))
        page = await browser.new_page(viewport={"width": 1280, "height": 980}, device_scale_factor=1)
        page.on('pageerror', lambda error: errors.append(str(error)))
        async def route(request):
            nonlocal state
            url = urlparse(request.request.url)
            if url.path.startswith('/api/'):
                if fail:
                    await request.fulfill(status=503, body='unavailable')
                    return
                if url.path == '/api/color':
                    params = parse_qs(url.query)
                    state = {k: int(params[k][0]) for k in ['r','g','b','w','brightness']}
                    state['power'] = params['power'][0] == '1'
                    writes.append(dict(state))
                    await asyncio.sleep(.15)
                await request.fulfill(content_type='application/json', body=json.dumps(state))
            else:
                file = ROOT / 'main' / ('index.html' if url.path == '/' else url.path.lstrip('/'))
                if file.is_file():
                    await request.fulfill(path=str(file))
                else:
                    await request.fulfill(status=404)
        await page.route('http://ore.test/**', route)
        await page.goto('http://ore.test/')
        await page.wait_for_function("!document.getElementById('controls').disabled")
        assert not writes, 'Loading must not change the device'
        assert await page.locator('#brightness').input_value() == '61'
        assert await page.locator('#power').get_attribute('aria-checked') == 'false'
        await page.locator('#power').click()
        await page.wait_for_function("document.getElementById('connection').dataset.state === 'online'")
        assert writes[-1]['power'] and writes[-1]['brightness'] == 61
        await page.locator('[data-preset="diamond"]').click()
        await page.wait_for_function("document.getElementById('connection').dataset.state === 'online'")
        assert (state['r'],state['g'],state['b'],state['w']) == (0,255,255,0)
        # Many input events should collapse into the latest desired color.
        before = len(writes)
        await page.locator('#wSlider').evaluate("el => { for(let i=0;i<=255;i++){el.value=i;el.dispatchEvent(new Event('input'));} }")
        await page.wait_for_function("document.getElementById('connection').dataset.state === 'online'")
        assert state['w'] == 255 and len(writes) - before == 1
        # New edits while a request is in flight must win over its old response.
        await page.locator('#brightness').fill('25')
        await page.wait_for_timeout(120)
        await page.locator('#brightness').fill('78')
        await page.wait_for_function("document.getElementById('connection').dataset.state === 'online'")
        assert state['brightness'] == 78
        assert await page.locator('#brightness').input_value() == '78'
        fail = True
        await page.locator('[data-preset="redstone"]').click()
        await page.wait_for_function("document.getElementById('connection').dataset.state === 'error'")
        assert await page.locator('#retry').is_visible()
        fail = False
        await page.locator('#retry').click()
        await page.wait_for_function("document.getElementById('connection').dataset.state === 'online'")
        assert state['r'] == 255 and state['g'] == 0
        # Refresh reads state and preserves it, including the power switch.
        count = len(writes)
        await page.reload()
        await page.wait_for_function("!document.getElementById('controls').disabled")
        assert len(writes) == count
        await page.locator('[data-preset="diamond"]').click()
        await page.wait_for_function("document.getElementById('connection').dataset.state === 'online'")
        await page.screenshot(path='/tmp/ore-desktop.png', full_page=True)
        for width in (320, 390, 768):
            await page.set_viewport_size({'width':width,'height':844})
            assert await page.evaluate('document.documentElement.scrollWidth <= window.innerWidth'), f'Overflow at {width}px'
            assert await page.locator('#power').is_visible()
            if width == 390:
                await page.screenshot(path='/tmp/ore-mobile.png', full_page=True)
        assert not errors, errors
        # A disconnected initial load must leave controls disabled, then recover.
        fail = True
        await page.reload()
        await page.wait_for_function("document.getElementById('connection').dataset.state === 'error'")
        assert await page.locator('#power').is_disabled()
        fail = False
        await page.locator('#retry').click()
        await page.wait_for_function("!document.getElementById('controls').disabled")
        await browser.close()
    print('PASS: initial sync, presets, power, debounce, request ordering, failure/retry, reload, 3 responsive widths')

if __name__ == '__main__':
    asyncio.run(main())
