import { test, expect } from '@playwright/test'
import { login } from './login'
test('主子结算只显示当日核验数据，保留前导零和长金额，切日清空', async ({ page }) => {
  await login(page, 'admin')
  const bill = {
    balance: '9007199254740993.01',
    opening: '10',
    holdingPnl: '0',
    closePnl: '0',
    fee: '0',
    margin: '0',
    exchangeCost: '0',
    available: '10',
    closingLots: '2',
    opened: '12',
    closeToday: '8',
    closeYesterday: '3',
  }
  const subtotal = { master: '01', account: '002', currency: 'CNY', count: 1, bill }
  await page.route('**/api/market-schedule/portfolio/families**', (route) => {
    const day = new URL(route.request().url()).searchParams.get('day')
    return route.fulfill({
      json:
        day === '2026-12-25'
          ? {
              day,
              masters: [{ ...subtotal, account: '' }],
              accounts: [subtotal],
              books: [
                {
                  ...subtotal,
                  stream: 'PF-1',
                  exchangeMargin: '12345.67',
                  market: 'SHFE',
                  contract: 'AG2703',
                  version: '3',
                  counter: 'CT1',
                },
              ],
              counters: [
                {
                  code: 'CT1',
                  id: '1',
                  external: '00011',
                  vendor: 'CTP',
                  broker: 'A',
                  snapshot: 'new',
                  stale: true,
                  csv: 'old',
                  template: 'new form',
                  author: 'admin',
                },
              ],
            }
          : { day, masters: [], accounts: [], books: [], counters: [] },
    })
  })
  await page.goto('/#/settlement')
  await page.getByRole('link', { name: '主子账户结算' }).click()
  await expect(page.getByRole('table', { name: '主账户汇总' })).toContainText('9,007,199,254,740,993.01')
  await expect(page.getByRole('table', { name: '独立结算' })).toContainText('002')
  await expect(page.getByRole('table', { name: '柜台对账' })).toContainText('需重核')
  const contracts = page.getByRole('table', { name: '合约明细' })
  await expect(contracts).toContainText('12 / 8 / 3')
  await expect(contracts).toContainText('12,345.67')
  await page.getByRole('button', { name: '核对账单' }).click()
  await expect(page.getByRole('dialog')).toContainText('不含客户加收')
  await expect(page.getByRole('dialog')).toContainText('00011')
  await expect(page.getByLabel('柜台结算单', { exact: true })).toHaveValue('new form')
  await page.getByRole('button', { name: '关闭', exact: true }).last().click()
  await page.setViewportSize({ width: 390, height: 844 })
  await page.locator('.family input[type=date]').fill('2026-12-26')
  await expect(page.locator('.family')).toContainText('暂无账簿')
  await expect(page.getByRole('table', { name: '主账户汇总' })).toHaveCount(0)
})

test('跨日结算保留初版差额、缺失和柜台差异，跳转查看指定日期', async ({ page }) => {
  await login(page, 'admin')
  const amounts = {
    net: '9007199254740993.01',
    change: '-12.30',
    holdingPnl: '5.00',
    closePnl: '6.00',
    fee: '1.00',
    income: '0.25',
    cost: '0.75',
  }
  const day = '2026-12-24'
  await page.route('**/api/market-schedule/portfolio/period**', (route) => {
    const params = Object.fromEntries(new URL(route.request().url()).searchParams)
    return route.fulfill({
      json: {
        ...params,
        revision: 'a'.repeat(64),
        days: 2,
        groups: [
          {
            target: '001',
            currency: 'CNY',
            missing: 0,
            corrected: 1,
            corrections: 2,
            amounts,
            lines: [
              {
                day,
                stream: 'PF-3',
                master: '001',
                account: '002',
                market: 'EX0',
                contract: 'A01',
                counter: 'C1',
                version: '3',
                amounts,
              },
            ],
          },
          {
            target: '003',
            currency: 'CNY',
            missing: 1,
            corrected: 0,
            corrections: 0,
            amounts: null,
            lines: [{ day, stream: 'PF-4', issue: '未上场', amounts: null }],
          },
        ],
        checks: [
          { day, counter: 'C1', status: '结算已变化，需重核', differences: null },
          { day, counter: 'C2', status: '已复核', differences: 0 },
        ],
      },
    })
  })
  await page.goto('/#/settlement')
  await page.getByRole('link', { name: '主子账户结算' }).click()
  await page.getByRole('button', { name: '跨日结算分析' }).click()
  const dialog = page.getByRole('dialog', { name: '跨日结算分析' })
  await dialog.getByLabel('起始日').fill(day)
  await dialog.getByLabel('截止日').fill('2026-12-25')
  const query = dialog.getByRole('button', { name: '查询', exact: true })
  await query.click()
  const table = dialog.getByRole('table', { name: '跨日盈亏汇总' })
  await expect(table).toContainText('9,007,199,254,740,993.01')
  await expect(table).toContainText('不可用')
  await dialog.getByRole('button', { name: '导出 Excel' }).click()
  const confirm = page.getByRole('dialog', { name: '导出 Excel' })
  await expect(confirm).toContainText('全部 6 行')
  await expect(confirm).toContainText('按主账户及币种')
  await confirm.getByRole('button', { name: '确认生成' }).click()
  const jobs = page.getByRole('dialog', { name: '报表任务中心' })
  await expect(jobs).toContainText('跨日结算分析')
  await jobs.getByRole('button', { name: '关闭', exact: true }).click()
  await table.getByRole('button', { name: '001' }).click()
  await expect(dialog.getByRole('table', { name: '跨日账簿明细' })).toContainText('-12.30')
  await dialog.getByLabel('汇总方式').selectOption('account')
  await expect(dialog.getByRole('table')).toHaveCount(0)
  await expect(dialog.getByRole('button', { name: '导出 Excel' })).toBeDisabled()
  await query.click()
  await page.setViewportSize({ width: 390, height: 844 })
  await dialog.getByRole('button', { name: '柜台差异' }).click()
  const checks = dialog.getByRole('table', { name: '跨日柜台差异' })
  await expect(checks.getByRole('row').filter({ hasText: 'C1' })).toContainText('不可用')
  await expect(checks.getByRole('row').filter({ hasText: 'C2' }).getByRole('cell').nth(2)).toHaveText(
    '0',
  )
  await checks.getByRole('button', { name: day }).first().click()
  await expect(dialog).not.toBeVisible()
  await expect(page.locator('.family input[type=date]')).toHaveValue(day)
})
