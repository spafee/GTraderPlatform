import { readFile } from 'node:fs/promises'
import { test, expect } from '@playwright/test'
import { login } from './login'

test('report dimensions, drilldown, saved filters and an asynchronous Excel workbook stay on the selected sample', async ({
  page,
}) => {
  test.setTimeout(45000)
  await login(page, 'admin')
  await page.goto('/#/reports')
  const menu = page.getByRole('navigation', { name: '报表分类' })
  await expect(menu.getByRole('button')).toHaveCount(11)
  await expect(
    page.getByRole('table', { name: '账户日报汇总' }).locator('tbody tr').first(),
  ).toBeVisible()
  await menu.getByRole('button', { name: '成交报表' }).click()
  await page.getByLabel('报表起始日').fill('2026-12-25')
  await page.getByLabel('报表账户组').selectOption('自营交易')
  await page.getByRole('button', { name: '维度与筛选' }).click()
  await expect(page.getByLabel('按币种分组')).toBeDisabled()
  const excel = page.getByRole('button', { name: '导出 Excel' })
  await expect(excel).toBeDisabled()
  const query = page.getByRole('button', { name: '查询', exact: true })
  await query.click()
  const table = page.getByRole('table', { name: '成交报表汇总' })
  const row = table.getByRole('row').filter({ hasText: '8001001' })
  await expect(row).toHaveCount(1)
  await expect(row.getByRole('cell').nth(5)).toHaveText('6')
  await expect(row.getByRole('cell').nth(10)).toHaveText('4')
  await page.getByLabel('图表指标').selectOption('lots')
  const line = page.getByRole('button', { name: '折线图' })
  await line.click()
  await expect(line).toHaveAttribute('aria-pressed', 'true')
  const plot = page.getByRole('img', { name: /成交手数/ })
  await expect(plot.locator('svg')).toBeVisible()
  await plot.press('Home')
  await expect(page.locator('.readout')).toContainText('8001001')
  await page.getByRole('button', { name: '仅表格' }).click()
  await expect(plot).toHaveCount(0)
  await row.getByRole('button', { name: '下钻' }).click()
  const detail = page.getByRole('table', { name: '成交报表明细' })
  const corrected = detail.getByRole('row').filter({ hasText: '8001001-F4' })
  await expect(corrected).toContainText('已更正')
  await expect(corrected).toContainText('6,120.2')
  await expect(detail.getByRole('row').filter({ hasText: '8001001-F5' })).toContainText('已冲销')
  await expect(detail.getByRole('row').filter({ hasText: '8001001-O6' })).toContainText('未决')
  await expect(detail).not.toContainText('8001002')
  await page.getByRole('button', { name: '返回上级汇总' }).click()
  await expect(row).toHaveCount(1)
  await page.getByLabel('按合约分组').check()
  await page.getByLabel('筛选合约').fill('IF2701')
  await query.click()
  await expect(row).toContainText('IF2701')
  const plans = page.getByRole('button', { name: '查询方案', exact: true })
  const name = '按合约汇总' + Date.now()
  await plans.click()
  const dialog = page.getByRole('dialog')
  await dialog.getByLabel('方案名称').fill(name)
  await dialog.getByRole('button', { name: '保存方案' }).click()
  const plan = dialog.getByRole('row').filter({ hasText: name })
  await expect(plan).toContainText('IF2701')
  await dialog.getByRole('button', { name: '关闭', exact: true }).click()
  await menu.getByRole('button', { name: '账户日报' }).click()
  await plans.click()
  await plan.getByRole('button', { name: '应用' }).click()
  await expect(row).toContainText('IF2701')
  await expect(page.getByRole('button', { name: '移除合约条件' })).toContainText('IF2701')
  await excel.click()
  await expect(dialog).toContainText('IF2701')
  const submission = page.waitForResponse(
    (r) => new URL(r.url()).pathname === '/api/reports/jobs' && r.request().method() === 'POST',
  )
  await dialog.getByRole('button', { name: '确认生成' }).click()
  const job = await submission
  expect(job.ok(), await job.text()).toBe(true)
  const id = (await job.json()).id
  const selected = dialog
    .getByRole('table', { name: '报表任务' })
    .getByRole('row')
    .filter({ has: page.getByRole('cell', { name: '#' + id, exact: true }) })
  await expect(selected).toContainText('可下载', { timeout: 15000 })
  const file = page.waitForEvent('download')
  await selected.getByRole('button', { name: '下载 Excel' }).click()
  const download = await file
  expect(download.suggestedFilename()).toBe('报表-fills-' + id + '.xlsx')
  expect((await readFile(await download.path())).subarray(0, 2).toString()).toBe('PK')
  await dialog.getByRole('button', { name: '关闭', exact: true }).click()
  await plans.click()
  await plan.getByRole('button', { name: '删除' }).click()
  const remove = page.waitForResponse(
    (r) => r.url().includes('/api/reports/plans/') && r.request().method() === 'DELETE',
  )
  await dialog.getByRole('button', { name: '确认删除' }).click()
  expect((await remove).ok()).toBe(true)
  await expect(dialog.getByRole('button', { name: '保存方案' })).toBeVisible()
  await expect(plan).toHaveCount(0)
})

test('mobile report reader sees unavailable fee income separately from zero and no Excel entry', async ({
  page,
}) => {
  await page.setViewportSize({ width: 390, height: 844 })
  await login(page, 'viewer')
  await page.goto('/#/reports')
  await page
    .getByRole('navigation', { name: '报表分类' })
    .getByRole('button', { name: '手续费统计' })
    .click()
  await page.getByLabel('图表指标').selectOption('feeIncome')
  await expect(page.getByText('当前指标没有可用数值')).toBeVisible()
  await expect(page.getByRole('table', { name: '手续费统计汇总' })).toContainText('不可用')
  await expect(page.getByRole('button', { name: /导出 Excel|任务中心/ })).toHaveCount(0)
  await page.getByRole('button', { name: '维度与筛选' }).click()
  await page.getByLabel('统计周期').selectOption('quarter')
  await page.getByRole('button', { name: '查询', exact: true }).click()
  await expect(page.getByRole('table', { name: '手续费统计汇总' })).toContainText('2026-10-01')
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
})

test('风险事件可按来源、范围、事项及管理复核状态筛选', async ({ page }) => {
  await login(page, 'admin')
  await page.goto('/#/reports')
  await page
    .getByRole('navigation', { name: '报表分类' })
    .getByRole('button', { name: '风险事件统计' })
    .click()
  await page.getByRole('button', { name: '维度与筛选' }).click()
  await page.getByLabel('筛选数据来源').selectOption('simulation')
  await page.getByLabel('筛选对象范围').selectOption('family')
  await page.getByLabel('筛选风险事项').selectOption('warning')
  await page.getByLabel('筛选状态').selectOption('pending')
  const response = page.waitForResponse(
    (r) =>
      r.url().endsWith('/api/reports/query') &&
      r.request().postDataJSON().query.filters.riskAction === 'warning',
  )
  await page.getByRole('button', { name: '查询', exact: true }).click()
  const result = await response
  expect(result.ok()).toBeTruthy()
  expect(result.request().postDataJSON().query.filters).toMatchObject({
    riskSource: 'simulation',
    riskScope: 'family',
    riskAction: 'warning',
    state: 'pending',
  })
  await expect(page.getByText('当前条件没有匹配数据，统计不可用')).toBeVisible()
})
