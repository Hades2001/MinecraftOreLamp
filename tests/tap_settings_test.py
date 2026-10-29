"""Real webpage and LIS2DW12 settings test; resets twice and restores initial level.
Run with IDF Python, Playwright/Chromium, --url and --port.
"""
import argparse
import asyncio
import subprocess
import sys
import time
from playwright.async_api import async_playwright

async def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('--url',required=True)
    parser.add_argument('--port',required=True)
    parser.add_argument('--expect-initial',type=int)
    args=parser.parse_args();base=args.url.rstrip('/')
    async with async_playwright() as p:
        browser=await p.chromium.launch()
        context=await browser.new_context(viewport={'width':390,'height':844})
        async def read():
            r=await context.request.get(base+'/api/tap',timeout=3000)
            assert r.ok
            return await r.json()
        async def wait(level=None):
            end=time.monotonic()+45;last=None
            while time.monotonic()<end:
                try:
                    last=await read()
                    if last['ready'] and last['applied_sensitivity']==last['sensitivity'] and (level is None or last['sensitivity']==level):
                        assert last['threshold_mg']==(11-last['sensitivity'])*62.5,last
                        return last
                except Exception as exc:last=str(exc)
                await asyncio.sleep(.2)
            raise AssertionError(last)
        async def set_level(level):
            r=await context.request.post(base+'/api/tap/config',data={'sensitivity':level})
            assert r.ok,await r.text()
            return await wait(level)
        async def reset():
            result=await asyncio.to_thread(subprocess.run,[sys.executable,'-m','esptool','--chip','esp32s3','--port',args.port,'--after','hard_reset','chip_id'],capture_output=True,text=True,timeout=25)
            assert result.returncode==0,result.stdout+result.stderr
            await asyncio.sleep(2)
        initial=await wait();original=initial['sensitivity']
        if args.expect_initial is not None:assert original==args.expect_initial,initial
        errors=[];page=await context.new_page();page.on('pageerror',lambda e:errors.append(str(e)))
        try:
            for level in (1,10,8):
                value=await set_level(level)
                assert value['errors']==initial['errors'],value
            for body in ('{}','{"sensitivity":0}','{"sensitivity":11}','{"sensitivity":1.5}',
                         '{"sensitivity":true}','{"sensitivity":"8"}','{"sensitivity":8,"extra":1}',
                         '{"sensitivity":8,"sensitivity":9}','{"sensitivity":8}junk','{"sensitivity":8}\0'):
                r=await context.request.post(base+'/api/tap/config',data=body,headers={'Content-Type':'application/json'})
                assert r.status==400,(body,r.status)
                assert (await read())['sensitivity']==8
            await page.goto(base)
            await page.wait_for_function("!document.getElementById('tapControls').disabled")
            assert await page.locator('#tapSensitivity').input_value()=='8'
            await page.locator('#tapSensitivity').fill('6')
            await wait(6)
            await page.wait_for_function("document.getElementById('tapMessage').textContent==='Applied and saved. Retained after restart.'")
            assert await page.evaluate('document.documentElement.scrollWidth <= innerWidth')
            await reset()
            restored=await wait(6)
            assert restored['errors']==0,restored
            await page.reload()
            await page.wait_for_function("!document.getElementById('tapControls').disabled && document.getElementById('tapSensitivity').value==='6'")
            assert not errors,errors
            print('PASS: levels 1/10/8 read back, invalid values rejected, real slider applied 6 and retained through reset',flush=True)
        finally:
            await set_level(original)
            await reset()
            restored=await wait(original)
            assert restored['errors']==0,restored
            await page.reload()
            await page.wait_for_function("!document.getElementById('tapControls').disabled")
            assert await page.locator('#tapSensitivity').input_value()==str(original)
            await page.screenshot(path='build/validation/ore-tap-slider-mobile.png',full_page=True)
            await browser.close()
        print('PASS: original sensitivity restored and confirmed through a second reset',flush=True)

if __name__=='__main__':
    asyncio.run(main())
