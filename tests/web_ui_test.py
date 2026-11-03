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
    tap = dict(ready=True,sensitivity=8,applied_sensitivity=8,debounce_ms=180)
    tap_writes=[]
    fail_tap=False
    apply_tap=True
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
                if url.path in ('/api/tap','/api/tap/config'):
                    if request.request.method=='POST':
                        if fail_tap:
                            await request.fulfill(status=500,body='save failed');return
                        await asyncio.sleep(.15)
                        value=request.request.post_data_json['sensitivity']
                        tap_writes.append(value);tap.update(request.request.post_data_json)
                        if apply_tap:tap['applied_sensitivity']=value
                    await request.fulfill(content_type='application/json',body=json.dumps(tap));return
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
        for preset,channels in [('diamond',(0,255,255,0)),('redstone',(255,0,0,0)),
                                ('iron',(0,0,0,255)),('gold',(255,136,0,0))]:
            await page.locator('#brightness').fill('17')
            await page.wait_for_function("document.getElementById('connection').dataset.state === 'online'")
            await page.locator(f'[data-preset="{preset}"]').click()
            await page.wait_for_function("document.getElementById('connection').dataset.state === 'online'")
            assert state['brightness']==100 and state['power'], preset
            assert tuple(state[k] for k in ('r','g','b','w'))==channels
            assert await page.locator('#brightness').input_value()=='100'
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
        await page.wait_for_function("!document.getElementById('tapControls').disabled")
        assert not tap_writes, 'Loading must not save sensitivity'
        assert await page.locator('#tapSensitivity').input_value()=='8'
        await page.locator('#tapSensitivity').fill('1')
        await page.wait_for_function("document.getElementById('tapMessage').textContent==='Applied and saved. Retained after restart.'")
        assert tap['sensitivity']==1 and tap_writes[-1]==1
        await page.locator('#tapSensitivity').evaluate("el=>{for(let i=2;i<=10;i++){el.value=i;el.dispatchEvent(new Event('input'));}}")
        await page.wait_for_function("document.getElementById('tapMessage').textContent==='Applied and saved. Retained after restart.'")
        assert tap_writes==[1,10],tap_writes
        await page.locator('#tapSensitivity').fill('2')
        await page.wait_for_timeout(230)
        await page.locator('#tapSensitivity').fill('6')
        await page.wait_for_function("document.getElementById('tapMessage').textContent==='Applied and saved. Retained after restart.'")
        assert tap['sensitivity']==6 and await page.locator('#tapSensitivity').input_value()=='6'
        fail_tap=True
        await page.locator('#tapSensitivity').fill('4')
        await page.wait_for_function("document.getElementById('tapMessage').textContent.includes('Could not confirm save')")
        assert tap['sensitivity']==6
        fail_tap=False
        await page.wait_for_function("document.getElementById('tapMessage').textContent==='Applied and saved. Retained after restart.'")
        assert tap['sensitivity']==4
        apply_tap=False
        await page.locator('#tapSensitivity').fill('8')
        await page.wait_for_function("document.getElementById('tapMessage').textContent==='Applying tap settings…'")
        tap['applied_sensitivity']=8
        apply_tap=True
        await page.wait_for_function("document.getElementById('tapMessage').textContent==='Applied and saved. Retained after restart.'")
        before=len(tap_writes)
        await page.reload()
        await page.wait_for_function("!document.getElementById('tapControls').disabled")
        assert await page.locator('#tapSensitivity').input_value()=='8' and len(tap_writes)==before
        assert await page.locator('#tapDebounce').input_value()=='180'
        await page.locator('#tapDebounce').fill('50')
        await page.wait_for_function("document.getElementById('tapMessage').textContent==='Applied and saved. Retained after restart.'")
        assert tap['debounce_ms']==50 and tap['sensitivity']==8
        await page.locator('#tapDebounce').fill('1000')
        await page.wait_for_function("document.getElementById('tapMessage').textContent==='Applied and saved. Retained after restart.'")
        assert tap['debounce_ms']==1000
        await page.locator('#tapDebounce').fill('200')
        await page.locator('#tapSensitivity').fill('7')
        await page.wait_for_function("document.getElementById('tapMessage').textContent==='Applied and saved. Retained after restart.'")
        assert tap['debounce_ms']==200 and tap['sensitivity']==7
        fail_tap=True
        await page.locator('#tapDebounce').fill('180')
        await page.wait_for_function("document.getElementById('tapMessage').textContent.includes('Could not confirm save')")
        fail_tap=False
        await page.wait_for_function("document.getElementById('tapMessage').textContent==='Applied and saved. Retained after restart.'")
        await page.reload()
        await page.wait_for_function("!document.getElementById('tapControls').disabled")
        assert await page.locator('#tapDebounce').input_value()=='180' and tap['sensitivity']==7
        # A physical tap updates the device independently of this browser.
        count = len(writes)
        state.update(r=0,g=0,b=0,w=255,brightness=100,power=False)
        await page.wait_for_function("document.querySelector('[data-preset=iron]').getAttribute('aria-pressed') === 'true'", timeout=3000)
        assert len(writes)==count, 'Polling a physical color change must not write it back'
        assert await page.locator('#brightness').input_value()=='100'
        assert await page.locator('#power').get_attribute('aria-checked')=='false'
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
    print('PASS: sensitivity defaults/bounds/coalescing/last edit/retry/apply confirmation/reload; physical color update polling, initial sync, presets, power, debounce, request ordering, failure/retry, reload, 3 responsive widths')

if __name__ == '__main__':
    asyncio.run(main())
