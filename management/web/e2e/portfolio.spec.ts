import { expect, test, type Page } from '@playwright/test'
import { login } from './login'
import type { Ledger } from '../src/rollover/portfolio'
import type { DailyStatement, Tariffs } from '../src/rollover/ledger'

const day = '2026-12-24',
  next = '2026-12-25'
const first: Ledger = {
  stream: 'PF-1',
  account: '000900719925474099',
  market: 'SHFE',
  contract: 'AG2703',
  product: 'AG',
  currency: 'CNY',
  allocation: '100000.00',
  day: '',
  version: '',
  balance: '',
  position: '',
  margin: '',
  available: '',
  state: 'registered',
}
const second: Ledger = { ...first, stream: 'PF-2', account: '8001002', allocation: '50000.00' }
const another: Ledger = { ...first, stream: 'PF-3', contract: 'AG2706' }
function preview(row: Ledger): Tariffs {
  const current = {
    account: row.account,
    contract: row.contract,
    currency: row.currency,
    version: row === first ? '10001' : '10002',
    mark: '100',
    fillPrice: '99',
    priceRevision: '1',
    riskMargin: '100.00',
    settlementMargin: '101.00',
    opening: row.allocation,
    marginSource: '1',
    feeSource: '1',
    openFee: row === first ? '2.00' : '3.00',
    closeTodayFee: '1.50',
    closeYesterdayFee: '1.10',
    day,
  }
  return { current, next: { ...current, version: '20001', day: next, fillPrice: '100' } }
}
const statement: DailyStatement = {
  opening: '100000.00',
  previousLots: '0',
  opened: '1',
  closeToday: '0',
  closeYesterday: '0',
  closingLots: '1',
  holdingPnl: '0.00',
  closePnl: '0.00',
  fee: '0.00',
  margin: '100.00',
  balance: '100000.00',
  equity: '100000.00',
  available: '99900.00',
  exchangeCost: '0.00',
  companyIncome: '0.00',
  discount: '0.00',
  rebate: '0.00',
}
async function fixture(page: Page, published = false) {
  await login(page, 'admin')
  const base = [first, second, another]
  const items = published
    ? base.map((r) => ({
        ...r,
        state: 'published',
        day,
        version: '1',
        balance: r.allocation,
        position: '1',
        margin: '100.00',
      }))
    : base
  const current = {
    day,
    version: '1',
    adjustment: '0',
    revision: '',
    account: first.account,
    contract: first.contract,
    currency: 'CNY',
    group: '一组',
    rateVersion: '10001',
    statement,
    published: true,
    mark: '100',
  }
  const captured: Record<string, unknown>[] = []
  await page.route('**/api/market-schedule**', async (route) => {
    const request = route.request()
    const { pathname, searchParams } = new URL(request.url())
    if (request.method() === 'POST') {
      const body = request.postDataJSON()
      if (pathname.endsWith('/market-schedule/preview'))
        return route.fulfill({ json: preview(base.find((r) => r.stream === body.market)!) })
      captured.push(body)
      if (pathname.endsWith('/portfolio')) return route.fulfill({ json: { streams: ['PF-1', 'PF-2'] } })
      if (pathname.endsWith('/revisions/preview')) return route.fulfill({ json: { id: '901' } })
      return route.fulfill({ json: { ids: ['301', '302'] } })
    }
    if (pathname.endsWith('/portfolio/versions'))
      return route.fulfill({
        json: {
          ...first,
          day,
          run: '23',
          snapshot: 'pinned',
          items: [
            {
              version: '1',
              job: '',
              posted: true,
              at: '2026-12-24T08:00:00.000Z',
              mark: '100',
              rate: '101',
              bill: statement,
            },
          ],
        },
      })
    if (pathname.endsWith('/portfolio')) {
      const selected = items.filter(
        (r) => !searchParams.has('stream') || r.stream === searchParams.get('stream'),
      )
      return route.fulfill({
        json: {
          items: selected.map((r) =>
            r.stream === 'PF-1' ? { ...r, backlog: { count: 3, limit: 3, oldest: '2026-12-21' } } : r,
          ),
          total: selected.length,
          totals: searchParams.get('day')
            ? [
                {
                  account: first.account,
                  currency: first.currency,
                  allocation: '200000.00',
                  complete: false,
                  balance: '0.00',
                  margin: '0.00',
                  available: '0.00',
                },
              ]
            : [],
        },
      })
    }
    const market = searchParams.get('market')
    if (pathname.endsWith('/revisions'))
      return route.fulfill({
        json: { market, connected: true, busy: false, items: [], current: [current], hasMore: false },
      })
    if (pathname.endsWith('/revisions/901')) {
      const delta = Object.fromEntries(Object.keys(statement).map((k) => [k, '0']))
      Object.assign(delta, { closingLots: '-1', margin: '-100.00', available: '100.00' })
      const after = {
        ...current,
        version: '2',
        adjustment: '-1',
        statement: { ...statement, closingLots: '0', margin: '0.00', available: '100000.00' },
      }
      return route.fulfill({
        json: {
          ...captured.at(-1),
          id: '901',
          through: day,
          state: 'preview',
          proposer: 'admin',
          rows: [{ day, before: current, after, delta }],
        },
      })
    }
    return route.fulfill({
      json: {
        market,
        markets: [{ market, day, next, zone: 'Asia/Shanghai' }],
        versions: [],
        runs: [],
        connected: true,
      },
    })
  })
  await page.goto('/#/rollover?schedule=1&portfolio=1')
  return {
    captured,
    dialog: page.getByRole('dialog'),
    table: page.getByRole('table', { name: '组合账簿明细' }),
  }
}

test('mocked portfolio registers exact allocations and batches only matching reviewed daily previews', async ({
  page,
}) => {
  const { dialog, captured, table } = await fixture(page)
  await expect(table).toContainText('截止容量已满')
  await expect(table).toContainText('最早 2026-12-21')
  await page.getByRole('button', { name: '登记账簿' }).click()
  await dialog
    .getByLabel('账簿清单')
    .fill('SHFE ' + first.account + ' AG2703 100000.00\nSHFE ' + second.account + ' AG2703 50000.00')
  await dialog.getByLabel('登记原因').fill('核对分配')
  await dialog.getByRole('button', { name: '核对清单' }).click()
  await dialog.getByRole('button', { name: '确认登记' }).click()
  await expect(dialog).toContainText('PF-2')
  expect(captured[0]).toMatchObject({
    items: [
      { account: first.account, allocation: first.allocation },
      { account: second.account, allocation: second.allocation },
    ],
  })
  await dialog.getByRole('button', { name: '关闭', exact: true }).click()
  await page.getByLabel('选择账簿 PF-1').check()
  await expect(page.getByLabel('选择账簿 PF-3')).toBeDisabled()
  await page.getByLabel('选择账簿 PF-2').check()
  await page.getByRole('button', { name: '批量计划' }).click()
  await dialog.getByLabel('首次模拟成交价').fill('99')
  await dialog.getByLabel('申请原因').fill('分户计划')
  await dialog.getByRole('button', { name: '核对申请' }).click()
  await expect(dialog.locator('details.tariffs')).toHaveCount(2)
  await dialog.getByRole('button', { name: '确认提交' }).click()
  await expect(dialog).toContainText('#302')
  expect(captured[1]).toMatchObject({
    items: [
      { market: first.stream, rates: preview(first) },
      { market: second.stream, rates: preview(second) },
    ],
  })
})

test('mocked mobile portfolio separates batch marking and single-ledger position changes', async ({
  page,
}) => {
  const { dialog, table, captured } = await fixture(page, true)
  await page.setViewportSize({ width: 390, height: 844 })
  await page.getByLabel('结算日', { exact: true }).fill(day)
  await page.getByRole('button', { name: '查询', exact: true }).click()
  await expect(page.getByRole('table', { name: '组合账簿账户合计' })).toContainText('不可用')
  await page.getByLabel('选择账簿 PF-1').check()
  await page.getByLabel('选择账簿 PF-2').check()
  await expect(page.getByLabel('选择账簿 PF-3')).toBeDisabled()
  await page.getByRole('button', { name: '批量改价' }).click()
  await dialog.getByLabel('新结算价').fill('100.50')
  await dialog.getByLabel('更正原因').fill('修订结算价')
  await dialog.getByRole('button', { name: '核对改价' }).click()
  await dialog.getByRole('button', { name: '确认追溯重算' }).click()
  await expect(dialog).toContainText('#301')
  expect(captured[0]).toMatchObject({
    items: [
      { market: first.stream, adjustment: '0' },
      { market: second.stream, adjustment: '0' },
    ],
  })
  await dialog.getByRole('button', { name: '关闭', exact: true }).click()
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
  await table.getByRole('link', { name: '更正', exact: true }).first().click()
  await page.getByRole('button', { name: '申请更正' }).click()
  await dialog.getByLabel('起始日持仓调整量').fill('-2')
  await dialog.getByLabel('更正原因').fill('账簿核对')
  await expect(dialog.getByRole('button', { name: '追溯重算' })).toBeDisabled()
  await dialog.getByLabel('起始日持仓调整量').fill('-1')
  await dialog.getByRole('button', { name: '追溯重算' }).click()
  await expect(dialog.getByRole('table', { name: '结算单字段差异' })).toContainText('-100.00')
  expect(captured[1]).toMatchObject({
    market: first.stream,
    target: first.account,
    adjustment: '-1',
    mark: '',
    rates: false,
    scope: 'account',
  })
})

test('mobile published ledger links to the exact verified report', async ({ page }) => {
  const { table } = await fixture(page, true)
  await page.setViewportSize({ width: 390, height: 844 })
  await table
    .getByRole('button', { name: day + ' · V1' })
    .first()
    .click()
  await expect(page.getByRole('table', { name: '结算版本差额' })).toContainText('99,900.00')
  await expect(page.getByRole('button', { name: '导出全部版本' })).toBeVisible()
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
})
