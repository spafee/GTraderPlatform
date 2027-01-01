import { expect, test } from '@playwright/test'
import { login, firstLoginApi } from './login'

test('sample observations, management-only approval and a distinct shared scope', async ({
  page,
  browser,
  baseURL,
}) => {
  await login(page, 'admin')
  const role = '风险独立复核测试',
    group = '风险独立测试组',
    username = 'riskbrowser',
    password = 'Risk-Example123'
  const headers = { 'X-GTrader-Request': '1' }
  for (const [kind, body] of [
    [
      'roles',
      { name: role, permissions: ['accounts.read', 'trades.read', 'funds.read', 'risk.read', 'review'] },
    ],
    ['groups', { name: group, role, accounts: ['8001001'] }],
    ['users', { username, password, group, enabled: true }],
  ] as const) {
    const saved = await page.request.post('/api/access/' + kind, {
      headers,
      data: { ...body, reason: '离线风险验证' },
    })
    expect(saved.status()).toBe(200)
  }
  await page.goto('/#/risk-control?account=8001001')
  const table = page.getByRole('table', { name: '风险观察指标' })
  await expect(table.getByRole('row').filter({ hasText: '日内最大亏损' })).toContainText('8,000.00')
  await expect(table.getByRole('row').filter({ hasText: '日内最大回撤' })).toContainText('20,000.00')
  const quantity = table.getByRole('row').filter({ hasText: '单笔最大数量' })
  await expect(quantity).toContainText('4 手')
  await quantity.getByRole('button', { name: '设限' }).click()
  const dialog = page.getByRole('dialog')
  await dialog.getByLabel('上限（手）').fill('3')
  await dialog.getByLabel('申请原因').fill('独立处置限额演练')
  await dialog.getByRole('button', { name: '核对申请' }).click()
  await dialog.getByRole('button', { name: '确认提交' }).click()
  const cases = page.getByRole('table', { name: '风险申请' })
  await expect(cases).toContainText('待复核')
  await cases.getByRole('button', { name: '详情' }).first().click()
  await expect(dialog).toContainText('不能复核本人的申请')
  await dialog.getByRole('button', { name: '关闭', exact: true }).click()
  const reviewer = await browser.newPage({ baseURL })
  try {
    await firstLoginApi(reviewer.request, { username, password })
    await reviewer.goto('/#/risk-control?account=8001001')
    await reviewer.getByRole('button', { name: '申请与复核' }).click()
    await reviewer.getByRole('button', { name: '复核', exact: true }).first().click()
    await reviewer.getByLabel('复核意见').fill('仅作观察')
    await reviewer.getByRole('button', { name: '通过管理复核' }).click()
    await reviewer.getByRole('button', { name: '确认提交' }).click()
    const requests = reviewer.getByRole('table', { name: '风险申请' })
    await expect(requests).toContainText('管理复核通过')
    await expect(requests).toContainText('冻结')
    await expect(requests).toContainText('未接通')
    await reviewer.getByRole('button', { name: '风险指标' }).click()
    await expect(reviewer.getByRole('row').filter({ hasText: '单笔最大数量' })).toContainText('越限')
    await expect(reviewer.getByRole('button', { name: '处置申请' })).toHaveCount(0)
    for (const kind of ['deskPause', 'deskResume', 'deskLoss']) {
      // The last independent approval changes the observation revision.
      await page.reload()
      await page.getByRole('button', { name: '申请与复核' }).click()
      await expect(cases.locator('tbody tr').first()).toContainText('管理复核通过')
      await page.getByRole('button', { name: '处置申请' }).click()
      await dialog.getByLabel('处置动作').selectOption(kind)
      if (kind === 'deskLoss') await dialog.getByLabel('每户亏损限额（CNY）').fill('480.00')
      if (kind === 'deskResume') {
        const id = await cases.locator('tbody tr').first().locator('td').first().innerText()
        await dialog.getByLabel('原限制编号').fill(id.replace('#', '').trim())
      }
      await dialog.getByLabel('申请原因').fill('模拟交易核验')
      await dialog.getByRole('button', { name: '核对申请' }).click()
      await expect(dialog.getByRole('button', { name: '确认提交' })).toBeDisabled()
      await dialog.getByLabel(/输入范围标识/).fill('8001001')
      await dialog.getByRole('button', { name: '确认提交' }).click()
      await expect(dialog).toBeHidden()
      await expect(cases.locator('tbody tr').first()).toContainText('待复核')
      await reviewer.getByRole('button', { name: '刷新风险观察' }).click()
      await reviewer.getByRole('button', { name: '申请与复核' }).click()
      await requests.getByRole('button', { name: '复核', exact: true }).first().click()
      if (kind === 'deskLoss') await expect(reviewer.getByRole('dialog')).toContainText('480.00 CNY')
      await reviewer.getByLabel('复核意见').fill('核对模拟交易范围')
      await reviewer.getByRole('button', { name: '通过管理复核' }).click()
      await reviewer.getByLabel(/输入范围标识/).fill('8001001')
      await reviewer.getByRole('button', { name: '确认提交' }).click()
      await expect(requests.locator('tbody tr').first()).toContainText('模拟核验 0/1')
      if (kind === 'deskResume') await expect(requests).toContainText('已解除')
      if (kind === 'deskLoss') {
        await requests.locator('tbody tr').first().getByRole('button', { name: '详情' }).click()
        const receipts = reviewer.getByRole('table', { name: '逐户模拟核验' })
        await expect(receipts).toContainText('待核验')
        await expect(receipts).toContainText('8001001')
        await reviewer.getByLabel('筛选回执账户').fill('8001002')
        await expect(reviewer.getByText('没有匹配的账户', { exact: true })).toBeVisible()
        await reviewer.keyboard.press('Escape')
      }
    }
  } finally {
    await reviewer.close()
  }
  await page.getByRole('button', { name: '风险指标' }).click()
  await page.getByLabel('风险范围').selectOption('group')
  await page.getByLabel('选择风险账户组').selectOption('自营交易')
  await expect(table.getByRole('row').filter({ hasText: '日内最大亏损' })).toContainText('不可用')
  await expect(table.getByRole('row').filter({ hasText: '单笔最大数量' })).toContainText('不可用')
  await page.setViewportSize({ width: 390, height: 844 })
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
})

test('family monitor keeps account, trader, contract and revision together', async ({ page }) => {
  await login(page, 'admin')
  const master = '931001',
    account = '931002',
    day = '2026-12-25',
    currency = 'CNY'
  const at = '2026-12-25T05:00:00Z'
  await page.route('**/api/risk/watch?*', async (route) => {
    const r = await page.request.get(
      '/api/risk/watch?source=simulation&scope=account&target=8001001&currency=CNY&day=' + day,
    )
    const data = await r.json()
    await route.fulfill({
      json: { ...data, snapshot: { ...data.snapshot, scope: 'family', target: master } },
    })
  })
  let stale = false
  await page.route('**/api/mandates/trading-book?*', async (route) => {
    const q = new URL(route.request().url()).searchParams
    if (q.get('view') === 'family') {
      expect(q.get('account')).toBe(master)
      expect(q.get('currency')).toBe(currency)
      return route.fulfill({
        json: {
          master,
          currency,
          at,
          pin: 'v1',
          remaining: '56400.00',
          settlements: ['SHFE', 'DCE', 'INE'].map((market, i) => ({
            market,
            day,
            calendarVersion: '15',
            ownerCut: '9007199254740993',
            revision: String(i),
          })),
          members: [
            { account: master, base: '0.00', warning: '暂无回执' },
            {
              account,
              base: '1000000.00',
              remaining: '37360.00',
              floating: '-600.00',
              dynamicEquity: '998920.00',
              valuationAt: at,
              riskPercent: '24.0259',
              pending: 1,
              confirmedNet: '-480.00',
              lossReached: true,
              lossCase: '78',
              lossLimit: '480.00',
              lossWarning: '触及亏损限额，仅可平仓',
            },
          ],
          performance: [
            {
              account,
              trader: 'T02',
              counter: 'CN01',
              counterVersion: '9',
              market: 'CFFEX',
              product: 'IF',
              contract: 'IF2702',
              lines: 1,
              executed: 1,
              closed: 1,
              fee: '4.50',
              realized: '-300.00',
              net: '-304.50',
            },
          ],
          buckets: ['T01', 'T02'].map((trader, i) => ({
            trader,
            account,
            contract: 'IF270' + (i + 1),
            currency,
            orders: 1,
            pending: i,
            rejected: 0,
            working: 2,
            executed: 1,
          })),
        },
      })
    }
    expect(Object.fromEntries(q)).toMatchObject({
      account,
      day,
      currency,
      trader: 'T02',
      contract: 'IF2702',
      pin: 'v1',
    })
    if (stale) return route.fulfill({ status: 409, json: { error: '风险快照已变化，请返回主账户刷新' } })
    await route.fulfill({
      json: {
        rows: [],
        orders: [
          {
            request: 'req002',
            row: 1,
            trader: 'T02',
            contract: 'IF2702',
            currency,
            state: 'pending',
            price: '4000',
            lots: 3,
            working: 2,
            executed: 1,
            cancelled: 0,
          },
        ],
        size: 30,
        total: 1,
        at,
      },
    })
  })
  await page.goto(
    '/#/risk-control?id=1&scope=family&target=' + master + '&currency=CNY&source=simulation&day=' + day,
  )
  await page.getByRole('button', { name: '主子风险监控' }).click()
  const overview = page.getByRole('dialog', { name: '主子账户风险监控' })
  await expect(overview).toContainText('56400.00')
  await overview.getByText('交易员业绩与柜台成交', { exact: false }).click()
  const performance = overview.getByRole('table', { name: '成交业绩汇总' })
  await expect(performance).toContainText('-304.50')
  await overview.getByLabel('业绩分组', { exact: true }).selectOption('counter')
  await page.route('**/api/mandates/trading-book/export', async (route) => {
    expect(route.request().postDataJSON()).toEqual({ master, day, currency, pin: 'v1', axis: 'counter' })
    await route.fulfill({ status: 409, json: { error: '风险快照已变化，请返回主账户刷新' } })
  })
  await overview.getByRole('button', { name: '导出业绩' }).click()
  const confirm = page.getByRole('dialog', { name: '导出 Excel' })
  await expect(confirm).toContainText('按柜台账户')
  await confirm.getByRole('button', { name: '确认生成' }).click()
  await expect(confirm.getByRole('alert')).toContainText('风险快照已变化')
  await expect(confirm.getByRole('button', { name: '确认生成' })).toHaveCount(0)
  await confirm.getByRole('button', { name: '关闭', exact: true }).click()
  await performance.getByRole('button', { name: 'CN01 · v9' }).click()
  const drill = page.waitForRequest(
    (r) =>
      r.url().includes('/mandates/trading-book?') &&
      new URL(r.url()).searchParams.get('counter') === 'CN01',
  )
  await overview.getByRole('button', { name: '成交委托', exact: true }).click()
  expect(Object.fromEntries(new URL((await drill).url()).searchParams)).toMatchObject({
    pin: 'v1',
    counterVersion: '9',
    account,
    trader: 'T02',
    contract: 'IF2702',
  })
  const original = page.getByRole('dialog', { name: '模拟资金核对' })
  await expect(original).toContainText('req002')
  await page.keyboard.press('Escape')
  await expect(original).not.toBeVisible()
  await overview.getByText('交易员业绩与柜台成交', { exact: false }).click()
  const cuts = overview.getByRole('table', { name: '模拟核心结算回执' })
  await expect(cuts.getByRole('row').filter({ hasText: 'SHFE' })).toContainText('已截止，尚无上场回执')
  await expect(cuts.getByRole('row').filter({ hasText: 'DCE' })).toContainText('首次上场已确认')
  await expect(cuts.getByRole('row').filter({ hasText: 'INE' })).toContainText(
    '重新上场已确认 · 第 2 次',
  )
  await expect(cuts).toContainText('9007199254740993')
  await expect(overview).toContainText('触及亏损限额，仅可平仓')
  await expect(overview).toContainText('-480.00')
  await expect(overview).toContainText('998920.00')
  await expect(overview).toContainText('24.0259%')
  await expect(overview).toContainText('模拟估值时点 ' + at)
  await overview.getByRole('button', { name: '待核对 1' }).click()
  await expect(overview.getByRole('button', { name: /931002/ })).toHaveCount(0)
  await overview.getByRole('button', { name: '风险预警 1' }).click()
  await expect(overview).toContainText('亏损触限 · 待撤 1 笔')
  await overview.getByRole('button', { name: /931002/ }).click()
  await overview.getByLabel('核对交易员').selectOption('T02')
  await expect(overview).not.toContainText('IF2701')
  await overview.getByRole('button', { name: '查看委托' }).click()
  const detail = page.getByRole('dialog', { name: '模拟资金核对' })
  await expect(detail).toContainText('req002')
  stale = true
  await detail.getByRole('button', { name: '查询', exact: true }).click()
  await expect(detail).toContainText('风险快照已变化')
  await expect(detail).not.toContainText('req002')
})
