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
