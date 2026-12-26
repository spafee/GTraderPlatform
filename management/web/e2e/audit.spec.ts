import { expect, test } from '@playwright/test'
import { login } from './login'

test('audit filters, exact field diff and linked requests', async ({ page }) => {
  await login(page, 'admin')
  const headers = { 'X-GTrader-Request': '1' }
  const fields = { base: 'EUR', quote: 'JPY', day: '2028-06-23', rate: '0.12345678' }
  const created = await page.request.post('/api/ops/fx', {
    headers,
    data: { fields, version: 0, reason: '审计界面演练' },
  })
  expect(created.status()).toBe(200)
  const data = { fields: { ...fields, rate: '0.12345679' }, version: 1, reason: '复核模拟汇率' }
  const saved = await page.request.put('/api/ops/fx', { headers, data })
  expect(saved.status()).toBe(200)
  const rejected = await page.request.put('/api/ops/fx', { headers, data })
  expect(rejected.status()).toBe(409)
  await page.getByRole('link', { name: '操作日志' }).click()
  await page.getByRole('button', { name: '更多筛选' }).click()
  await page.locator('[name=audit-username]').fill('admin')
  await page.locator('[name=audit-action]').fill('修改汇率')
  await page.locator('[name=audit-target]').fill('EUR / JPY / 2028-06-23')
  await page.getByRole('button', { name: '查询', exact: true }).click()
  const rows = page.getByRole('table', { name: '操作日志' }).locator('tbody tr')
  await expect(rows).toHaveCount(1)
  await expect(rows.first()).toContainText('复核模拟汇率')
  await rows.first().getByRole('button', { name: '查看详情' }).click()
  const dialog = page.getByRole('dialog', { name: '操作记录' })
  await expect(dialog).toContainText(saved.headers()['x-request-id'])
  await expect(dialog).toContainText('PUT /api/ops/:kind')
  await expect(dialog.getByRole('row').filter({ hasText: '汇率' }).getByRole('cell')).toHaveText([
    '汇率',
    '0.12345678',
    '0.12345679',
  ])
  await dialog.getByRole('button', { name: '同一对象' }).click()
  await expect(rows).toHaveCount(2)
  await rows.first().getByRole('button', { name: '查看详情' }).click()
  await dialog.getByRole('button', { name: '同一请求' }).click()
  await expect(rows).toHaveCount(1)
  await expect(page.locator('[name=audit-requestId]')).toHaveValue(saved.headers()['x-request-id'])
  await page.getByRole('button', { name: '重置', exact: true }).click()
  await page
    .locator('.el-select')
    .filter({ has: page.getByRole('combobox', { name: '操作结果' }) })
    .click()
  await page.getByRole('option', { name: '已拒绝' }).click()
  await page.locator('[name=log-search]').fill(rejected.headers()['x-request-id'])
  await page.getByRole('button', { name: '查询', exact: true }).click()
  await expect(rows).toHaveCount(1)
  await expect(rows.first()).toContainText('HTTP 409')
  await page.setViewportSize({ width: 390, height: 844 })
  await page.getByRole('button', { name: '更多筛选' }).click()
  await expect(page.locator('[name=audit-from]')).toBeVisible()
  // The desktop dropdown leaves the DOM after the transition.
  await expect
    .poll(() => page.evaluate(() => document.documentElement.scrollWidth))
    .toBeLessThanOrEqual(390)
})
