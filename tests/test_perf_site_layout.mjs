import assert from 'node:assert/strict';
import { resolve } from 'node:path';
import { pathToFileURL } from 'node:url';
import { chromium } from 'playwright-core';

const [index, executablePath] = process.argv.slice(2);
assert.ok(index && executablePath, 'usage: node test_perf_site_layout.mjs INDEX CHROME');
const browser = await chromium.launch({ executablePath, headless: true });
try {
  for (const width of [320, 375, 390, 431, 1280]) {
    const page = await browser.newPage({ viewport: { width, height: 850 } });
    // Keep external web fonts and analytics out of the offline page fixture.
    await page.route(/^https?:/, (route) => route.abort());
    await page.goto(pathToFileURL(resolve(index)).href);
    const cold = page.locator('#btab-cold');
    assert.equal(await cold.getAttribute('aria-selected'), 'true');
    assert.ok(await page.locator('#cold-chart svg').isVisible());
    assert.ok(await page.locator('#code-panel-binding').isVisible());
    await page.locator('#btab-throughput').click();
    assert.equal(await cold.getAttribute('aria-selected'), 'false');
    const comparison = page.locator('#matched-table');
    await comparison.waitFor({ state: 'visible' });
    assert.equal(
      await comparison.evaluate((el) => el.scrollWidth - el.clientWidth),
      0,
      `fixed-bundle results overflow at ${width}px`,
    );
    for (const tab of ['js', 'binding', 'ws', 'cpp']) {
      await page.locator(`#code-tab-${tab}`).click();
      const panel = page.locator(`#code-panel-${tab}`);
      await panel.waitFor({ state: 'visible' });
      const overflow = await panel.evaluate((el) => {
        // Measure the authored lines without allowing CSS to hide an accidental wrap.
        el.style.whiteSpace = 'pre';
        const excess = el.scrollWidth - el.clientWidth;
        el.style.removeProperty('white-space');
        return excess;
      });
      assert.equal(overflow, 0, `${tab} example wraps at ${width}px`);
    }
    const label = page.getByText('GlobalEvictionCoordinator', { exact: true });
    for (const theme of ['dark', 'light']) {
      if (theme === 'light') await page.locator('#theme-toggle').click();
      const metrics = await label.evaluate((el) => {
        const root = document.documentElement;
        const text = document.createRange();
        text.selectNodeContents(el);
        const box = text.getBoundingClientRect();
        return {
          theme: root.dataset.theme,
          viewport: root.clientWidth,
          inner: innerWidth,
          scroll: root.scrollWidth,
          left: box.left,
          right: box.right,
        };
      });
      const context = JSON.stringify({ width, ...metrics });
      assert.equal(metrics.theme, theme, context);
      assert.equal(metrics.inner, width, context);
      assert.ok(metrics.viewport >= width - 30 && metrics.viewport <= width, context);
      assert.equal(metrics.scroll, metrics.viewport, context);
      assert.ok(
        metrics.left >= 0 && metrics.right > metrics.left && metrics.right <= metrics.viewport + 1,
        context,
      );
      console.log(context);
    }
    await page.close();
  }
} finally {
  await browser.close();
}
