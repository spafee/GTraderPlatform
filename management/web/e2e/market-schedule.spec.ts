import { expect, test } from '@playwright/test'
import { login, firstLoginApi } from './login'
import { createReleaseUser } from './settled'

test('reviewers without rate visibility cannot access a schedule, including by direct link', async ({
  page,
  browser,
  baseURL,
}) => {
  await login(page, 'admin')
  const credentials = await createReleaseUser(page, 'datesonly')
  const reviewer = await browser.newPage({ baseURL })
  try {
    await firstLoginApi(reviewer.request, credentials)
    const scheduleRequests: string[] = []
    reviewer.on('request', (request) => {
      if (request.url().includes('/api/market-schedule')) scheduleRequests.push(request.url())
    })
    await reviewer.goto('/#/rollover?schedule=1')
    await expect(reviewer.getByText('查看分市场调度需要费率读取权限', { exact: false })).toBeVisible()
    await expect(reviewer.getByRole('link', { name: '分市场调度' })).toHaveCount(0)
    await expect(reviewer.getByLabel('调度市场')).toHaveCount(0)
    await reviewer.getByRole('link', { name: '日期与开账' }).click()
    await expect(reviewer.getByLabel('交易市场', { exact: true })).toBeVisible()
    expect(scheduleRequests).toEqual([])
  } finally {
    await reviewer.close()
  }
})

test('market clocks use an independent reviewer and preserve the approved version across markets', async ({
  page,
  browser,
  baseURL,
}) => {
  test.setTimeout(60000)
  await login(page, 'admin')
  const credentials = await createReleaseUser(page, 'clockreview', ['rates.read'])
  await page.goto('/#/rollover')
  await page.getByRole('link', { name: '分市场调度' }).click()
  const market = page.getByLabel('调度市场')
  const create = page.getByRole('button', { name: '申请计划' })
  const dialog = page.getByRole('dialog')
  const versions = page.getByRole('table', { name: '计划版本' })
  await expect(market).toHaveValue('SIMX')
  await create.click()
  await dialog.getByLabel('起始交易日').fill('2026-12-25')
  for (const [name, clock] of [
    ['结算截止', '23:50'],
    ['日切', '00:10'],
    ['结算', '00:05'],
    ['结算数据上场', '00:04'],
  ]) {
    await dialog.getByLabel(name, { exact: true }).selectOption('timed')
    await dialog.getByLabel(name + '时间').fill(clock)
  }
  await dialog.getByLabel('结算截止相对日期').selectOption({ label: '前一日' })
  await dialog.getByLabel('申请原因').fill('跨夜计划')
  await expect(dialog).toContainText('不能早于结算')
  await expect(dialog.getByRole('button', { name: '核对申请' })).toBeDisabled()
  await dialog.getByLabel('结算数据上场时间').fill('00:15')
  await dialog.getByRole('button', { name: '核对申请' }).click()
  await expect(dialog).toContainText('前一日 23:50')
  await expect(dialog).toContainText('已过的定时时点')
  await dialog.getByRole('button', { name: '返回修改' }).click()
  await dialog.getByLabel('结算数据上场', { exact: true }).selectOption('immediate')
  await dialog.getByRole('button', { name: '核对申请' }).click()
  await expect(dialog).toContainText('复核通过后立即上场')
  await dialog.getByRole('button', { name: '确认提交' }).click()
  await expect(versions).toContainText('待复核')
  await expect(versions).toContainText('仅时点')
  await versions.getByRole('button', { name: '详情' }).click()
  await expect(dialog).toContainText('不能复核本人的申请')
  await page.keyboard.press('Escape')
  await expect(dialog).toHaveCount(0)
  await market.selectOption('CFFEX')
  await expect(versions).not.toContainText('23:50')
  const reviewer = await browser.newPage({ baseURL })
  try {
    await firstLoginApi(reviewer.request, credentials)
    await reviewer.goto('/#/approvals?kind=schedule&view=todo')
    await reviewer.getByRole('row').filter({ hasText: '跨夜计划' }).getByText('前往复核').click()
    await reviewer.getByRole('button', { name: '查看指定计划' }).click()
    await expect(reviewer.getByRole('dialog')).toContainText('23:50')
    await reviewer.keyboard.press('Escape')
    await reviewer.goto('/#/rollover?schedule=1')
    await expect(reviewer.getByRole('button', { name: '申请计划' })).toHaveCount(0)
    const entries = reviewer.getByRole('table', { name: '计划版本' })
    await entries.getByRole('button', { name: '复核', exact: true }).click()
    await reviewer.getByLabel('复核意见').fill('核对跨夜四时点')
    await reviewer.getByRole('button', { name: '通过计划' }).click()
    await reviewer.getByRole('button', { name: '确认提交' }).click()
    await expect(entries).toContainText('已批准')
  } finally {
    await reviewer.close()
  }
  await market.selectOption('SIMX')
  await expect(versions).toContainText('已批准')
  await page.setViewportSize({ width: 390, height: 844 })
  await create.click()
  await expect(dialog.getByLabel('结算数据上场', { exact: true })).toHaveValue('immediate')
  await dialog.getByLabel('变更').selectOption({ label: '停用' })
  await expect(dialog).toContainText('将停用')
  await dialog.getByLabel('适用范围').selectOption('special')
  await dialog.getByLabel('指定交易日').fill('2026-12-25')
  await dialog.getByLabel('结算数据上场', { exact: true }).selectOption('manual')
  await dialog.getByLabel('申请原因').fill('指定日人工上场')
  await expect(dialog).toContainText('另一位操作员')
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
  await dialog.getByRole('button', { name: '取消' }).click()
  await expect(versions).toContainText('复核后立即')
  await expect(versions.locator('tbody tr')).toHaveCount(1)
})

test('unknown publication can only be looked up and does not prevent independent rollover', async ({
  page,
}) => {
  await login(page, 'admin')
  const m = { market: 'SIMX', zone: 'America/New_York', day: '2026-12-25', next: '2026-12-28' }
  const manual = { mode: 'manual', clock: '', offset: 0 }
  const binding = { account: '000900719925474099', contract: 'DEMO99', fillPrice: '0.99' }
  const tariff = {
    ...binding,
    version: '800000000000000001',
    day: m.day,
    currency: 'USD',
    mark: '1.00',
    priceRevision: '1',
    opening: '100000.00',
    riskMargin: '1.00',
    settlementMargin: '1.01',
    openFee: '0.02',
    closeTodayFee: '0.03',
    closeYesterdayFee: '0.01',
    feeSource: '交易所 #11',
    marginSource: '交易所 #12',
  }
  const run = {
    ...m,
    binding,
    rates: {
      current: tariff,
      next: { ...tariff, fillPrice: tariff.mark, day: m.next, version: '800000000000000002' },
    },
    activeVersion: tariff.version,
    ownerAt: '2026-12-25T23:12:15Z',
    available: '100000.00',
    statement: {
      opening: '100000.00',
      previousLots: '0',
      opened: '1',
      closeToday: '0',
      closeYesterday: '0',
      closingLots: '1',
      holdingPnl: '1.00',
      closePnl: '0.00',
      fee: '0.02',
      margin: '1.01',
      balance: '100000.98',
      equity: '100000.98',
      available: '99999.97',
      exchangeCost: '0.01',
      companyIncome: '0.01',
      discount: '0.00',
      rebate: '0.00',
    },
    id: '12',
    version: '6',
    proposer: 'other',
    reviewer: 'checker',
    settler: 'operator',
    plan: { cutoff: manual, roll: manual, settle: manual, publish: manual },
    steps: { cutoff: 'done', roll: 'waiting', settle: 'done', publish: 'waiting' },
    at: { settle: '2026-12-25T23:12:00Z' },
    due: {},
    evidence: 'lots=1|fee_cents=2',
    activeDay: m.day,
  }
  let requests = 0
  let stage = 'unbound'
  await page.route('**/api/market-schedule**', async (route) => {
    if (route.request().method() === 'GET') {
      if (route.request().url().includes('/revisions?')) {
        return route.fulfill({
          json: {
            market: m.market,
            connected: true,
            busy: false,
            items: [],
            hasMore: false,
            current:
              stage === 'ready'
                ? [
                    {
                      ...binding,
                      day: m.day,
                      currency: tariff.currency,
                      group: '示例',
                      published: false,
                      mark: tariff.mark,
                      rateVersion: tariff.version,
                      statement: run.statement,
                      version: '1',
                      revision: '',
                    },
                  ]
                : [],
          },
        })
      }
      const batch =
        stage === 'ready'
          ? run
          : {
              ...run,
              binding: stage === 'unbound' ? undefined : binding,
              rates: undefined,
              statement: undefined,
              activeVersion: '',
              evidence: '',
              reviewer: '',
              steps: { cutoff: 'waiting', roll: 'waiting', settle: 'waiting', publish: 'waiting' },
            }
      return route.fulfill({
        json: {
          market: m.market,
          markets: [m],
          connected: true,
          versions: [],
          backlog: stage === 'ready' ? { count: 1, limit: 3, oldest: m.day } : undefined,
          runs:
            stage === 'ready'
              ? [
                  {
                    ...run,
                    id: '13',
                    day: m.next,
                    statement: undefined,
                    steps: { cutoff: 'waiting', roll: 'waiting', settle: 'waiting', publish: 'waiting' },
                  },
                  batch,
                ]
              : [batch],
        },
      })
    }
    requests++
    expect(route.request().url()).toContain('/runs/12/action')
    expect(route.request().postDataJSON()).toEqual({ action: 'publish', reason: '核对独立结算' })
    run.steps.publish = 'frozen'
    return route.abort()
  })
  await page.goto('/#/rollover?schedule=1')
  await expect(page.getByText('尚未绑定账户与合约', { exact: false })).toBeVisible()
  await expect(page.getByRole('button', { name: '人工结算截止' })).toHaveCount(0)
  stage = 'incomplete'
  await page.getByRole('button', { name: '刷新调度' }).click()
  await expect(page.getByText('缺少匹配的已审批费率快照', { exact: false })).toBeVisible()
  await expect(page.getByRole('button', { name: '人工结算截止' })).toHaveCount(0)
  stage = 'ready'
  await page.getByRole('button', { name: '刷新调度' }).click()
  const queue = page.getByRole('status', { name: '待上场积压' })
  await expect(queue).toContainText('还可截止 2 批')
  await expect(queue).toContainText('等待人工上场')
  await page.getByRole('button', { name: '定位最早批次' }).click()
  await expect(page.getByLabel('执行批次', { exact: true })).toHaveValue('12')
  expect(requests).toBe(0)
  const table = page.getByRole('table', { name: '批次时点' })
  await expect(table).toContainText('18:12:00')
  const statement = page.getByRole('region', { name: '每日结算单' })
  await expect(statement).toContainText('持仓盯市盈亏')
  await expect(statement).toContainText('99,999.97')
  await expect(statement).toContainText('未确认上场')
  await expect(page.getByText('交易端回执版本', { exact: false })).toContainText(tariff.version)
  await expect(page.getByText('回执时间')).toContainText('18:12:15')
  await page.setViewportSize({ width: 390, height: 844 })
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
  await page.getByRole('button', { name: '人工结算数据上场' }).click()
  const dialog = page.getByRole('dialog')
  await expect(dialog).toContainText(run.evidence)
  await expect(dialog).toContainText('99,999.97')
  await dialog.getByLabel('操作原因').fill('核对独立结算')
  await dialog.getByRole('button', { name: '核对操作' }).click()
  await dialog.getByRole('button', { name: '确认提交' }).click()
  await expect(dialog).toContainText('操作结果未知')
  await expect(dialog.getByRole('button', { name: '确认提交' })).toHaveCount(0)
  await dialog.getByRole('button', { name: '关闭', exact: true }).click()
  await expect(table).toContainText('冻结')
  await expect(queue).toContainText('勿重发')
  await expect(page.getByRole('button', { name: '人工结算数据上场' })).toHaveCount(0)
  await expect(page.getByRole('button', { name: '人工日切' })).toBeEnabled()
  await page.getByRole('button', { name: '查证冻结' }).click()
  await expect(dialog).toContainText('不重发指令')
  expect(requests).toBe(1)
})
