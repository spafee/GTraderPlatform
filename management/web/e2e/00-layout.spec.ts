import { test, expect } from '@playwright/test'
import { fillPreopen } from './preopen-form'
import { login } from './login'
import { pages } from '../src/navigation'
test('offline desktop and phone layouts use the same account and trading cutoff', async ({ page }) => {
  const errors: string[] = []
  page.on('pageerror', (e) => errors.push(e.message))
  await login(page, 'admin')
  for (const width of [1440, 390]) {
    await page.setViewportSize({ width, height: width === 390 ? 844 : 960 })
    await expect(page.locator('.topbar .mobile-brand')).toBeVisible({ visible: width === 390 })
    for (const { id: name, title } of pages) {
      await page.goto('/#/' + name)
      await expect(page.locator('#workspace h1')).toHaveText(title)
      if (['home', 'stats'].includes(name))
        await expect(page.locator('.trend-panel svg').last()).toBeVisible()
      else if (['accounts', 'risk'].includes(name))
        await expect(page.locator('.vxe-body--row').first()).toBeVisible()
      else if (name === 'risk-control')
        await expect(page.getByRole('table', { name: '风险观察指标' })).toBeVisible()
      else if (name === 'preopen') {
        await fillPreopen(page)
        await page.getByRole('button', { name: '开始检查' }).click()
        await expect(page.getByRole('table', { name: '开盘前检查结果' })).toBeVisible()
      } else await expect(page.locator('#workspace table').first()).toBeVisible()
      expect(await page.evaluate(() => document.documentElement.scrollWidth), name).toBeLessThanOrEqual(
        width,
      )
      if (process.env.MANAGER_CAPTURE === '1') {
        await page.screenshot({
          path: '../evidence/' + name + '-' + width + '.png',
          animations: 'disabled',
        })
      }
    }
  }
  expect(errors).toEqual([])
})
