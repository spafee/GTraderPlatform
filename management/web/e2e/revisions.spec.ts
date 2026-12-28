import { expect, test, type Page } from '@playwright/test'
import { login } from './login'
import type { Revision, RevisionRow } from '../src/rollover/revision'
import type { DailyStatement } from '../src/rollover/ledger'

const first = '2026-12-24',
  last = '2026-12-25'
const market = 'SIMX'
const book = {
  account: '000900719925474099',
  contract: 'DEMO99',
  currency: 'USD',
  group: '复核一组',
  rateVersion: '800000000000000001',
}
const statement: DailyStatement = {
  opening: '1000.00',
  previousLots: '0',
  opened: '1',
  closeToday: '0',
  closeYesterday: '0',
  closingLots: '1',
  holdingPnl: '1.00',
  closePnl: '0.00',
  fee: '0.00',
  margin: '1.00',
  balance: '1001.00',
  equity: '1001.00',
  available: '1000.00',
  exchangeCost: '0.00',
  companyIncome: '0.00',
  discount: '0.00',
  rebate: '0.00',
}
function history(): RevisionRow[] {
  const zero = Object.fromEntries(
    Object.keys(statement).map((k) => [k, '0.00']),
  ) as unknown as DailyStatement
  const a = { ...book, day: first, mark: '100', version: '1', published: true, revision: '', statement }
  const b = {
    ...a,
    day: last,
    mark: '102',
    statement: {
      ...statement,
      opening: '1001.00',
      previousLots: '1',
      opened: '0',
      holdingPnl: '2.00',
      balance: '1003.00',
      equity: '1003.00',
      margin: '1.02',
      available: '1001.98',
    },
  }
  return [
    {
      day: first,
      before: a,
      after: {
        ...a,
        version: '2',
        mark: '101',
        statement: {
          ...statement,
          holdingPnl: '2.00',
          balance: '1002.00',
          equity: '1002.00',
          margin: '1.01',
          available: '1000.99',
        },
      },
      delta: {
        ...zero,
        holdingPnl: '1.00',
        balance: '1.00',
        equity: '1.00',
        margin: '0.01',
        available: '0.99',
      },
    },
    {
      day: last,
      before: b,
      after: {
        ...b,
        version: '2',
        statement: { ...b.statement, opening: '1002.00', holdingPnl: '1.00' },
      },
      delta: { ...zero, opening: '1.00', holdingPnl: '-1.00' },
    },
  ]
}
async function mockHistory(page: Page, state?: Revision['state']) {
  await login(page, 'admin')
  const rows = history()
  const job: Revision = {
    id: '9007199254740999',
    market,
    day: first,
    through: last,
    scope: 'group',
    target: book.group,
    mark: '101',
    rates: true,
    reason: '核对昨日结算价',
    state: state ?? 'computing',
    proposer: state ? 'maker' : 'admin',
    reviewer: state === 'approved' ? 'checker' : '',
    operator: '',
    mode: 'manual',
    due: '',
    detail: '',
    prepared: false,
    created: '2026-12-25T09:00:00Z',
    confirmed: '',
    nonce: '',
    activeDay: '',
    fills: '',
    available: '',
    revision: '',
  }
  let listed = !!state,
    reads = 0
  const posts: Array<Record<string, string | boolean>> = []
  await page.route('**/api/market-schedule**', async (route) => {
    const req = route.request(),
      path = new URL(req.url()).pathname
    if (req.method() === 'POST') {
      const payload = req.postDataJSON()
      posts.push(payload)
      if (path.endsWith('/preview')) {
        listed = true
        return route.fulfill({ json: { id: job.id } })
      }
      expect(path).toMatch(new RegExp('/revisions/' + job.id + '/action$'))
      if (payload.action === 'publish') {
        job.state = 'frozen'
        job.nonce = 'original-nonce'
        return route.abort()
      }
      job.state = payload.action === 'approve' ? 'approved' : 'pending'
      return route.fulfill({ json: { ok: true } })
    }
    if (path.endsWith('/revisions')) {
      return route.fulfill({
        json: {
          market,
          connected: true,
          busy: job.state === 'frozen',
          current: rows.map((r) => r.before).reverse(),
          hasMore: false,
          items: listed ? [job] : [],
        },
      })
    }
    if (path.endsWith('/revisions/' + job.id)) {
      if (!state && reads++ === 0) return route.fulfill({ json: job })
      if (job.state === 'computing') job.state = 'preview'
      return route.fulfill({ json: { ...job, rows } })
    }
    return route.fulfill({
      json: {
        market,
        connected: true,
        markets: [{ market, zone: 'America/New_York', day: first, next: last }],
        versions: [],
        runs: [],
      },
    })
  })
  await page.goto('/#/rollover?schedule=1&revisions=1')
  return {
    dialog: page.getByRole('dialog'),
    posts,
    entries: page.getByRole('table', { name: '结算更正记录' }),
  }
}
test('mocked two-day correction checks each daily difference, including zero terminal movement, before independent review', async ({
  page,
}) => {
  const { dialog, posts, entries } = await mockHistory(page)
  await page.setViewportSize({ width: 390, height: 844 })
  await page.getByLabel('更正起始结算日').selectOption(first)
  await page.getByRole('button', { name: '申请更正' }).click()
  await dialog.getByLabel('更正范围').selectOption('group')
  await dialog.getByLabel('更正结算价').fill('101')
  await dialog.getByLabel('重选起始日').check()
  await dialog.getByLabel('更正原因').fill('核对昨日结算价')
  await dialog.getByRole('button', { name: '追溯重算' }).click()
  await expect(dialog).toContainText('后台正在逐日重算')
  await expect(dialog.getByRole('table', { name: '结算单字段差异' })).toContainText('+0.99')
  expect(posts[0]).toEqual({
    market,
    day: first,
    scope: 'group',
    target: book.group,
    mark: '101',
    rates: true,
    reason: '核对昨日结算价',
  })
  await dialog.getByRole('button', { name: last }).click()
  await expect(dialog.getByRole('table', { name: '结算单字段差异' })).toContainText('-1.00')
  await expect(dialog.getByRole('region', { name: '追溯重算差异' })).toContainText('末日影响 · ' + last)
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
  await dialog.getByLabel('操作意见').fill('逐日核对')
  await dialog.getByRole('button', { name: '提交独立复核' }).click()
  await dialog.getByRole('button', { name: '确认提交' }).click()
  await expect(entries).toContainText('待独立复核')
  expect(posts[1]).toEqual({ action: 'submit', reason: '逐日核对' })
  await entries.getByRole('button', { name: '查看 / 撤回' }).click()
  await expect(dialog).toContainText('不能复核本人')
  await expect(dialog.getByRole('button', { name: '通过更正' })).toHaveCount(0)
})
test('mocked timed republication uses explicit offset, blocks retry and allows original receipt lookup', async ({
  page,
}) => {
  const { dialog, posts, entries } = await mockHistory(page, 'approved')
  await entries.getByRole('button', { name: '上场', exact: true }).click()
  await expect(dialog.getByLabel('更正上场方式')).toHaveValue('manual')
  await dialog.getByLabel('更正上场方式').selectOption('timed')
  await dialog.getByLabel('定时上场时间（北京）').fill('2030-01-04T15:10')
  await expect(dialog).toContainText(/02:10:00 GMT[-−]5/)
  await dialog.getByLabel('操作意见').fill('安排更正')
  await dialog.getByRole('button', { name: '安排上场' }).click()
  await dialog.getByRole('button', { name: '确认提交' }).click()
  await expect(dialog).toContainText('操作结果未知')
  await expect(dialog.getByRole('button', { name: '确认提交' })).toHaveCount(0)
  expect(posts).toEqual([
    { action: 'publish', mode: 'timed', due: '2030-01-04T15:10:00+08:00', reason: '安排更正' },
  ])
  await dialog.getByRole('button', { name: '关闭', exact: true }).click()
  await entries.getByRole('button', { name: '查证', exact: true }).click()
  await expect(dialog).toContainText('original-nonce')
  await expect(dialog.getByRole('button', { name: '安排上场' })).toHaveCount(0)
  await dialog.getByLabel('操作意见').fill('查原更正')
  await dialog.getByRole('button', { name: '查证原回执' }).click()
  await expect(dialog).toContainText('不重发')
  expect(posts).toHaveLength(1)
})
