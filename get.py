import sys,time
from playwright.sync_api import sync_playwright
with sync_playwright() as p:
    b=p.chromium.launch(); pg=b.new_context(accept_downloads=True).new_page(); pg.goto('https://gofile.io/d/'+sys.argv[1],timeout=60000)
    pg.wait_for_timeout(8000); print(pg.inner_text('body')[:1500]); pg.screenshot(path='page.png')
    sel=pg.locator('button:has-text("Download"), a:has-text("Download")'); print('buttons',sel.count(),[sel.nth(i).inner_text() for i in range(sel.count())])
    for i in range(sel.count()):
        try:
            with pg.expect_download(timeout=20000) as d: sel.nth(i).click(timeout=5000)
            x=d.value; print('downloading',x.suggested_filename,time.time()); x.save_as('rom.zip'); print('done',time.time()); break
        except Exception as e: print(i,str(e)[:200])
    b.close()
