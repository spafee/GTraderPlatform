import { expect, test } from '@playwright/test'
import { readFile } from 'node:fs/promises'
import { login } from './login'
test('单户冻结、明细、筛选下钻与同口径导出', async ({ page }) => {
  await login(page, 'admin')
  const input = {
    clientId: 'ledger-' + Date.now(),
    kind: 'adjust',
    account: '8001010',
    currency: 'CNY',
    amount: '-12.45',
    reason: '核对冻结与过账的区别',
  }
  const headers = { 'X-GTrader-Request': '1' }
  const preview = await page.request.post('/api/funds/preview', { headers, data: input })
  expect(preview.status(), await preview.text()).toBe(200)
  const response = await page.request.post('/api/funds/requests', {
    headers,
    data: { ...input, token: (await preview.json()).token },
  })
  expect(response.status(), await response.text()).toBe(200)
  const request = (await response.json()).id
  await page.goto('/#/ledger?request=' + request)
  const total = page.getByRole('table', { name: '按币种汇总' })
  await expect(total).toContainText('CNY')
  await expect(total).toContainText('+12.45')
  const table = page.getByRole('table', { name: '资金变动明细' })
  await expect(table).toContainText('8001010')
  await expect(table).toContainText('冻结')
  await table.getByRole('button', { name: '详情' }).click()
  const dialog = page.getByRole('dialog')
  await expect(dialog).toContainText(input.reason)
  await expect(dialog).toContainText('本笔收付 0')
  await dialog.getByRole('button', { name: '关闭', exact: true }).click()
  await page.getByLabel('汇总维度').selectOption('account')
  await page.getByRole('button', { name: /8001010 · CNY/ }).click()
  await expect(page.getByLabel('流水币种')).toHaveValue('CNY')
  const downloaded = page.waitForEvent('download')
  await page.getByRole('button', { name: '导出流水' }).click()
  const file = await downloaded
  const csv = await readFile(await file.path(), 'utf8')
  expect(csv).toContain('人工调整,冻结,8001010,CNY')
  expect(csv).toContain(input.clientId)
  expect(csv.trim().split('\n')).toHaveLength(2)
  await page.setViewportSize({ width: 390, height: 844 })
  await expect(page.getByRole('heading', { name: '变动明细' })).toBeVisible()
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
})
