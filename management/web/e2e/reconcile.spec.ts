import { expect, test } from '@playwright/test'
import { login } from './login'

test('settlement quote visibility, cutoff-bound manual statement and independent follow-up', async ({
  page,
}) => {
  await login(page, 'admin')
  await page.goto('/#/reconcile?account=8001001')
  const fx = page.getByRole('table', { name: '本位币折算与汇兑损益' })
  await expect(fx).toContainText('USD')
  const headers = { 'X-GTrader-Request': '1' }
  const account = '93781239'
  const created = await page.request.post('/api/accounts', {
    headers,
    data: {
      id: account,
      name: '柜台核对专户',
      group: '自营交易',
      status: '正常',
      marginRate: '10',
      openRate: '0',
      closeRate: '0',
      todayRate: '0',
      reason: '对账独立演练',
    },
  })
  expect(created.status()).toBe(200)
  await page.goto('/#/reconcile?account=' + account)
  await expect(page.getByText(/未绑定柜台账户/)).toBeVisible()
  const enter = page.getByRole('button', { name: '录入对账单', exact: true })
  await expect(enter).toBeDisabled()
  const bound = await page.request.put('/api/accounts/' + account + '/bindings', {
    headers,
    data: {
      version: 1,
      traders: [],
      funds: [],
      counters: [{ counter: 'DEMO', external: 'REC002' }],
      reason: '模拟绑定',
    },
  })
  expect(bound.status()).toBe(200)
  await page.getByRole('button', { name: '刷新资金对账' }).click()
  await expect(enter).toBeEnabled()
  await enter.click()
  const dialog = page.getByRole('dialog')
  await dialog.getByLabel('CNY现金余额').fill('1.23')
  await dialog.getByLabel('对账说明').fill('独立差异演练')
  await dialog.getByRole('checkbox').check()
  await dialog.getByRole('button', { name: '预览核对' }).click()
  await expect(dialog.getByRole('table', { name: '对账差异' })).toContainText('-1.23')
  await dialog.getByRole('button', { name: '保存快照' }).click()
  await expect(dialog).toHaveCount(0)
  const row = page
    .getByRole('table', { name: '资金对账历史' })
    .getByRole('row')
    .filter({ hasText: account })
  await expect(row).toContainText('待处理')
  await row.getByRole('button', { name: '查看详情' }).click()
  await dialog.getByLabel('处理说明').fill('需核对原始外部凭证')
  await dialog.getByRole('button', { name: '提交复核' }).click()
  await dialog.getByRole('button', { name: '确认提交' }).click()
  await expect(row).toContainText('待复核')
  await row.getByRole('button', { name: '查看详情' }).click()
  await expect(dialog).toContainText('提交人以外的操作员复核')
  await dialog.getByRole('button', { name: '关闭', exact: true }).click()
  await page.setViewportSize({ width: 390, height: 844 })
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
})
