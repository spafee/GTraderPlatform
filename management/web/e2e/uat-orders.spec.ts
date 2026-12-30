import { test, expect } from '@playwright/test'
import { login } from './login'

test('only admins can open the configured read-only UAT batch', async ({ page }) => {
  await login(page, 'viewer')
  await page.goto('/#/trading')
  await expect(page.getByRole('heading', { name: '交易查询' })).toBeVisible()
  const entry = page.getByRole('button', { name: 'UAT 报撤核对' })
  await expect(entry).toHaveCount(0)
  expect((await page.request.get('/api/uat/orders')).status()).toBe(403)
})

test('admin sees no entry by default and can inspect a pinned batch when enabled', async ({ page }) => {
  await login(page, 'admin')
  await page.goto('/#/trading')
  await expect(page.getByRole('heading', { name: '交易查询' })).toBeVisible()
  const entry = page.getByRole('button', { name: 'UAT 报撤核对' })
  const run = process.env.MANAGER_UAT_RUN
  if (!run) {
    await expect(entry).toHaveCount(0)
    expect((await page.request.get('/api/uat/orders')).status()).toBe(404)
    return
  }
  const response = page.waitForResponse((r) => r.url().endsWith('/api/uat/orders'))
  await entry.click()
  const body = await (await response).json()
  const source = process.env.MANAGER_UAT_SOURCE || 'offline'
  expect(body).toMatchObject({ run, source, signed: false, readOnly: true })
  const dialog = page.getByRole('dialog', { name: 'UAT 报撤核对' })
  await expect(dialog).toContainText('未签名')
  await expect(dialog).toContainText(run)
  await expect(dialog).toContainText(source === 'offline' ? '离线模拟' : '外部模拟站点')
  const vendors = source === 'offline' ? ['CTP', 'TAP'] : [process.env.MANAGER_UAT_VENDOR!]
  expect(Object.keys(body.orders)).toEqual(vendors)
  for (const vendor of vendors) {
    const table = dialog.getByRole('table', { name: vendor + ' 三方记录' })
    const section = dialog
      .locator('section')
      .filter({ has: page.getByRole('table', { name: vendor + ' 三方记录' }) })
    const { symbol, ref, sys, priceTicks } = body.orders[vendor][0].working
    for (const value of [symbol, ref, priceTicks]) await expect(section).toContainText(value)
    expect(await section.locator('code').textContent()).toBe(sys)
    await expect(table.locator('tbody tr')).toHaveCount(3)
    for (const { working, canceled } of body.orders[vendor]) {
      const row = table.getByRole('row').filter({ hasText: working.source + '.tsv' })
      await expect(row).toContainText('WORKING 第 ' + working.line + ' 行')
      await expect(row).toContainText('CANCELED 第 ' + canceled.line + ' 行')
    }
  }
  await dialog.screenshot({ path: test.info().outputPath('orders.png') })
  await page.setViewportSize({ width: 375, height: 780 })
  expect(await dialog.evaluate((e) => e.scrollWidth <= e.clientWidth)).toBe(true)
  await page.keyboard.press('Escape')
  await expect(dialog).toHaveCount(0)
})
