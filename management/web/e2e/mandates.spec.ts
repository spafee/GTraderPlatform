import { expect, test } from '@playwright/test'
import { login, firstLogin } from './login'

test('权限模板申请、独立复核、按日试算和手机端受限提示', async ({ page, browser }) => {
  await login(page, 'admin')
  const suffix = String(Date.now())
  const username = 'review_' + suffix,
    password = 'Test-Review-' + suffix
  const create = async (kind: string, fields: Record<string, unknown>) => {
    const response = await page.request.post('/api/access/' + kind, {
      headers: { 'X-GTrader-Request': '1' },
      data: { ...fields, version: 0, reason: '独立复核用例' },
    })
    expect(response.status(), await response.text()).toBe(200)
  }
  const role = '独立复核' + suffix
  await create('roles', { name: role, permissions: ['accounts.read', 'mandates.read', 'review'] })
  await create('groups', { name: role, role, allAccounts: false, groups: [], accounts: ['8001001'] })
  await create('users', { username, password, enabled: true, group: role })
  await page.goto('/#/mandates?account=8001001')
  const dialog = page.getByRole('dialog')
  const btn = (name: string) => dialog.getByRole('button', { name, exact: true })
  await expect(page.getByText('当日无有效授权', { exact: false })).toBeVisible()
  await page.getByRole('button', { name: '模拟资金核对' }).click()
  await expect(dialog.getByText('当前实例暂无该账户的模拟账簿')).toBeVisible()
  await page.route('**/api/mandates/trading-book?*', (route) =>
    route.fulfill({
      json: {
        total: 31,
        size: 30,
        snapshot: 'A-31',
        orders: [
          {
            trader: 'T01',
            strategy: 'S1',
            request: '00091',
            row: 1,
            contract: 'IF2701',
            counter: 'CN01',
            currency: 'USD',
            direction: 'buy',
            price: '4000',
            lots: 5,
            executed: 2,
            cancelled: 0,
            working: 3,
            evidence: {
              at: '2026-12-25T02:00:00Z',
              master: '8001000',
              vendor: 'CTP',
              counterVersion: '4',
              revision: '17',
              fundVersion: '12',
              grant: '9007199254740993',
              receipt: 'ACK-00019',
              masterScope: { mode: 'restrict', grant: '27', receipt: 'MASTER-ACK-27' },
              margin: '600000.00',
              fee: '1200.00',
              sources: [
                {
                  kind: 'fee',
                  scope: 'account',
                  target: '8001001',
                  batch: '00034',
                  version: '2',
                  start: '2026-12-24',
                },
              ],
            },
            state: 'pending',
            caps: { orderLots: '5', grossLots: '7', dayLots: '8' },
            before: { gross: 2, day: 3 },
            held: '12345.6789',
            margin: '240000.00',
            fee: '480.00',
          },
        ],
        rows: [
          {
            currency: 'USD',
            master: '8001000',
            at: '2026-12-25T10:00:00Z',
            basis: '主子资金或成员已变化，待核对',
            held: '12345.6789',
            marked: '-4321.98',
            pending: 1,
            currentGrant: '18',
            currentCaps: { grossLots: '7', dayLots: '8' },
            quantities: [
              {
                contract: 'IF2701',
                opened: 5,
                working: 3,
                position: 2,
                gross: 5,
                day: 8,
                grossLeft: '2',
                dayLeft: '0',
              },
            ],
            positions: [
              {
                contract: 'IF2701',
                counter: 'CN01',
                counterVersion: '9007199254740993',
                purpose: 'arbitrage',
                side: 'long',
                multiplier: '300',
                lots: 2,
                overnightLots: 1,
                locked: 1,
                free: 1,
                average: '4000.12345678',
                notional: '2400074.0741',
                markTime: '2026-12-25T02:00:00Z',
                markSource: '市价单',
                markPrice: '4000',
                floating: '-74.0741',
                margin: '240000.00',
              },
            ],
          },
        ],
      },
    }),
  )
  await btn('刷新快照').click()
  await expect(dialog.locator('dd').filter({ hasText: '12,345.6789' })).toBeVisible()
  await expect(dialog.getByText('累计盯市盈亏')).toBeVisible()
  await expect(dialog.getByText('-4,321.98', { exact: true })).toBeVisible()
  await expect(dialog.getByRole('table', { name: '合约用量 USD' }).getByRole('cell')).toHaveText([
    'IF2701',
    '5',
    '3',
    '2',
    '5',
    '2',
    '8',
    '0',
  ])
  await expect(dialog.getByText('当前授权 18 · 单笔 未设 · 持仓 7 · 当日开仓 8')).toBeVisible()
  const positions = dialog.getByRole('table', { name: '当日持仓 USD' })
  await expect(positions.getByRole('cell')).toHaveText([
    'IF2701',
    'CN01 / 9007199254740993',
    '套利',
    '多',
    '2',
    '1',
    '1',
    '1',
    '300',
    '4,000.12345678',
    '2,400,074.0741',
    '240,000.00',
    '4,000',
    '-74.0741',
    '市价单 · 2026-12-25T02:00:00Z',
  ])
  const orders = dialog.getByRole('table', { name: '模拟委托明细' })
  await expect(orders).toContainText('00091 / 1')
  await expect(orders).toContainText('待撤')
  await expect(orders).toContainText('12,345.6789')
  const trace = orders.getByRole('button', { name: /准入依据/ })
  await trace.focus()
  await trace.press('Enter')
  await expect(trace).toHaveAttribute('aria-expanded', 'true')
  await expect(orders).toContainText('9007199254740993')
  await expect(orders).toContainText('ACK-00019')
  await expect(orders).toContainText('MASTER-ACK-27')
  await expect(orders).toContainText('当日开仓占用 3 / 8')
  await expect(orders).toContainText('1,200.00 USD')
  await expect(orders).toContainText('费率批次 00034')
  const second = page.waitForRequest(
    (r) => r.url().includes('/mandates/trading-book?') && r.url().includes('page=2'),
  )
  await btn('下一页').click()
  expect(new URL((await second).url()).searchParams.get('snapshot')).toBe('A-31')
  await expect(trace).toHaveAttribute('aria-expanded', 'false')
  await dialog.getByLabel('精确查询委托').fill('T01')
  const filtered = page.waitForRequest(
    (r) => r.url().includes('/mandates/trading-book?') && r.url().includes('filter=T01'),
  )
  await dialog.getByLabel('委托状态').selectOption('active')
  const params = new URL((await filtered).url()).searchParams
  expect(params.get('page')).toBe('1')
  expect(params.get('state')).toBe('active')
  await expect(orders).toBeVisible()
  await expect(dialog.getByText(/撤单待确认/)).toBeVisible()
  await expect(dialog.getByText(/主子资金或成员已变化/)).toBeVisible()
  await page.route('**/api/mandates/trading-book?*state=executions*', (route) =>
    route.fulfill({
      json: {
        rows: [],
        orders: [],
        total: 1,
        size: 30,
        executions: [
          {
            sequence: 31,
            phase: 'confirm',
            request: 'req002',
            row: 1,
            trader: 'T01',
            contract: 'IF2701',
            counter: 'CN01',
            evidence: { counterVersion: '7' },
            direction: 'buy',
            offset: 'open',
            price: '4000',
            delta: 1,
            executed: 2,
            deltaFee: '240.00',
            deltaMargin: '120000.00',
            currency: 'CNY',
          },
        ],
      },
    }),
  )
  await dialog.getByLabel('委托状态').selectOption('executions')
  const fills = dialog.getByRole('table', { name: '模拟分次成交明细' })
  for (const text of ['撤余确认时成交', 'req002 / 1', 'CN01 / 7', '240.00', '120,000.00'])
    await expect(fills).toContainText(text)
  await expect(orders).toHaveCount(0)
  await page.route('**/api/mandates/trading-book?*state=signals*', (route) =>
    route.fulfill({
      json: {
        rows: [],
        orders: [],
        total: 3,
        size: 30,
        snapshot: 'A-34',
        observations: ['admitted', 'denied', 'quiet'].map((result, i) => ({
          result,
          conditional: i !== 1,
          request: 'Q' + i,
          trader: 'T01',
          strategy: 'S' + i,
          contract: 'IF2701',
          counter: 'CN01',
          direction: i === 1 ? 'sell' : 'buy',
          threshold: i === 0 ? '9007199254740994' : '9007199254740993',
          bid: '9007199254740993',
          bidLots: '2',
          ask: i === 2 ? '9007199254740995' : '9007199254740994',
          askLots: '3',
          sequence: 3 - i,
          exchange: '2026-12-25T02:00:00.123456789Z',
          received: '2026-12-25T02:00:00.223456789Z',
          at: '2026-12-25T02:00:00.323456789Z',
          reason: i === 1 ? '本户可用额度不足' : '',
        })),
      },
    }),
  )
  await dialog.getByLabel('委托状态').selectOption('signals')
  const observations = dialog.getByRole('table', { name: '策略观察明细' })
  for (const label of [
    '一次条件单',
    '连续策略',
    '触发后准入',
    '触发后拒绝',
    '未触发',
    '本户可用额度不足',
    '卖一 ≤ 9007199254740993',
    '买一 ≥ 9007199254740993',
    '9007199254740995 × 3',
    '2026-12-25T02:00:00.123456789Z',
  ])
    await expect(observations).toContainText(label)
  await expect(orders).toHaveCount(0)
  await dialog.getByLabel('委托状态').selectOption('')
  await expect(orders).toBeVisible()
  await expect(observations).toHaveCount(0)
  await btn('关闭').click()
  await expect(dialog).toBeHidden()
  await page.getByRole('button', { name: '权限模板', exact: true }).click()
  const childScope = dialog.getByLabel('下属子账户范围')
  await childScope.selectOption('restrict')
  await expect(dialog).toContainText('双方均授权')
  await childScope.selectOption('independent')
  await expect(dialog).toContainText('解除主账户')
  await childScope.selectOption('')
  const manual = dialog.getByRole('checkbox', { name: '手工交易', exact: true })
  await expect(manual).not.toBeChecked()
  const condition = dialog.getByRole('checkbox', { name: '条件单', exact: true })
  await condition.check()
  await expect(dialog.getByText(/模拟条件限价单还须/)).toBeVisible()
  await condition.uncheck()
  const today = dialog.getByRole('checkbox', { name: '平今', exact: true })
  await today.check()
  await expect(dialog.getByRole('checkbox', { name: '平仓', exact: true })).not.toBeChecked()
  await today.uncheck()
  const name = '入金模板' + suffix
  await dialog.getByRole('textbox', { name: '模板名称' }).fill(name)
  await dialog.getByRole('checkbox', { name: '入金' }).check()
  await dialog.getByRole('textbox', { name: '操作原因' }).fill('仅允许入金')
  const restrict = dialog.getByRole('checkbox', { name: '仅允许指定柜台账户' })
  await restrict.check()
  await btn('核对变更').click()
  await expect(dialog).toContainText('不重复的柜台账户编号')
  const code = dialog.getByRole('textbox', { name: '允许的柜台账户编号' })
  await code.fill('Ab001，0001')
  await btn('核对变更').click()
  await expect(dialog).toContainText('仅允许 Ab001、0001')
  await btn('返回编辑').click()
  await expect(code).toHaveValue('Ab001, 0001')
  await restrict.uncheck()
  const limit = dialog.getByRole('textbox', { name: '合约持仓上限' })
  await limit.fill('0')
  await btn('核对变更').click()
  await expect(dialog).toContainText('合约持仓上限请留空')
  await limit.fill('8')
  await expect(code).toHaveCount(0)
  await btn('核对变更').click()
  await expect(dialog).toContainText('沿用主账户市场路由')
  await expect(dialog).toContainText('8 手')
  await expect(dialog).toContainText('禁止交易')
  await btn('确认保存').click()
  await expect(dialog).toHaveCount(0)
  await page.getByRole('button', { name: '申请交易权限', exact: true }).click()
  await dialog.getByLabel('选择权限模板').selectOption(name)
  await expect(dialog).toContainText('入金')
  await dialog.getByRole('textbox', { name: '操作原因' }).fill('单户权限申请')
  await btn('核对变更').click()
  await btn('提交申请').click()
  await expect(dialog).toHaveCount(0)
  const row = page.getByRole('row').filter({ hasText: name })
  await expect(row).toContainText('待复核')
  await row.getByRole('button', { name: '详情' }).click()
  await expect(dialog).toContainText('其他有权限的操作员复核')
  await expect(dialog).toContainText('8 手')
  await btn('关闭').click()
  const peer = await browser.newPage({ viewport: { width: 390, height: 844 } })
  try {
    await peer.goto('/')
    await firstLogin(peer, username, password)
    await expect(peer.getByRole('heading', { name: '系统总览', level: 1 })).toBeVisible()
    await peer.goto('/#/mandates?account=8001001')
    await expect(peer.getByRole('button', { name: '申请交易权限' })).toHaveCount(0)
    const decision = peer.getByRole('dialog')
    await peer.getByRole('row').filter({ hasText: name }).getByRole('button', { name: '复核' }).click()
    await decision.getByLabel('复核意见').fill('已核对该账户权限')
    await decision.getByRole('button', { name: '批准', exact: true }).click()
    await decision.getByRole('button', { name: '确认批准' }).click()
    await expect(decision).toHaveCount(0)
    await expect(peer.getByRole('row').filter({ hasText: name })).toContainText('已批准')
    await peer.getByRole('button', { name: '权限试算' }).click()
    await decision.getByLabel('试算业务').selectOption('deposit')
    await decision.getByRole('button', { name: '开始试算' }).click()
    await expect(decision).toContainText('权限检查通过')
    await decision.getByLabel('试算业务').selectOption('withdraw')
    await expect(decision).not.toContainText('权限检查通过')
    await decision.getByRole('button', { name: '开始试算' }).click()
    await expect(decision).toContainText('未授予该资金操作权限')
    expect(await peer.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
    await peer.keyboard.press('Escape')
    await page.reload()
    await page.getByRole('button', { name: '申请撤销授权' }).click()
    await page.getByLabel('撤销原因').fill('暂停账户授权')
    await page.getByRole('button', { name: '提交撤销申请' }).click()
    await expect(page.getByRole('dialog')).toHaveCount(0)
    await peer.reload()
    await peer
      .getByRole('row')
      .filter({ hasText: '撤销授权 #' })
      .getByRole('button', { name: '复核' })
      .click()
    await expect(decision).toContainText('此前已批准的未来授权')
    await decision.getByLabel('复核意见').fill('同意撤销')
    await decision.getByRole('button', { name: '批准', exact: true }).click()
    await decision.getByRole('button', { name: '确认批准' }).click()
    await expect(peer.getByText('当日无有效授权，按未授权处理')).toBeVisible()
  } finally {
    await peer.close()
  }
})

test('离线核心联验拒绝未绑定交易员，修改批次后清除回执', async ({ page }) => {
  await login(page, 'admin')
  await page.goto('/#/mandates?account=8001001')
  await page.getByRole('button', { name: '核心联验', exact: true }).click()
  const dialog = page.getByRole('dialog')
  await dialog.getByLabel('交易员编号').fill('unbound-demo')
  await dialog.getByLabel('合约', { exact: true }).fill('IF2701')
  await dialog.getByRole('button', { name: '查看该交易员的账户' }).click()
  await expect(dialog).toContainText('未找到该交易员绑定的账户')
  await dialog.getByLabel('委托限价').fill('4000')
  await dialog.getByRole('button', { name: '加入批次' }).click()
  await dialog.getByRole('combobox', { name: '方式', exact: true }).selectOption('strategy')
  await dialog.getByLabel('策略编号').fill('S-01')
  await dialog.getByRole('combobox', { name: '用途', exact: true }).selectOption('arbitrage')
  await dialog.getByRole('combobox', { name: '开平', exact: true }).selectOption('closeToday')
  await dialog.getByRole('combobox', { name: '方向', exact: true }).selectOption('sell')
  await dialog.getByLabel('委托手数').fill('5')
  await dialog.getByLabel('模拟成交手数').fill('2')
  await dialog.getByLabel('撤余', { exact: true }).uncheck()
  await dialog.getByLabel('另起下一批').check()
  await dialog.getByRole('button', { name: '加入批次' }).click()
  await expect(dialog.getByLabel('另起下一批')).not.toBeChecked()
  await expect(dialog).toContainText('第 2 批 · 第 2 笔')
  await expect(dialog).toContainText('剩余挂单 3 手')
  await expect(dialog).toContainText('卖平今')
  await expect(dialog.getByText(/套利.*S-01/)).toBeVisible()
  await expect(dialog).toContainText('S-01')
  await dialog.getByRole('button', { name: '执行离线联验' }).click()
  await expect(dialog).toContainText('交易员未绑定该交易账户')
  await dialog.getByRole('button', { name: '移除' }).first().click()
  await expect(dialog).toContainText('第 1 批 · 第 1 笔')
  await expect(dialog).not.toContainText('第 2 批')
  await expect(dialog).not.toContainText('交易员未绑定该交易账户')
  await dialog.getByRole('button', { name: '移除' }).click()
  await expect(dialog).not.toContainText('交易员未绑定该交易账户')
  await expect(dialog.getByRole('button', { name: '执行离线联验' })).toBeDisabled()
})

test('市价联验用模拟一档推导成交，切换类型不传限价或预填成交', async ({ page }) => {
  await login(page, 'admin')
  await page.goto('/#/mandates?account=8001001')
  await page.getByRole('button', { name: '核心联验', exact: true }).click()
  const d = page.getByRole('dialog')
  await d.getByLabel('交易员编号').fill('unbound-demo')
  await d.getByLabel('合约', { exact: true }).fill('IF2701')
  await d.getByLabel('委托手数').fill('5')
  const carry = d.getByLabel('按隔夜费率预留')
  await expect(carry).not.toBeChecked()
  await carry.check()
  await d.getByRole('combobox', { name: '开平', exact: true }).selectOption('closeToday')
  await expect(carry).toHaveCount(0)
  await d.getByRole('combobox', { name: '开平', exact: true }).selectOption('open')
  await expect(carry).not.toBeChecked()
  await carry.check()
  await d.getByLabel('委托限价').fill('4100')
  await d.getByLabel('模拟成交手数').fill('3')
  await d.getByLabel('委托类型').selectOption({ label: '市价（最优一档，余撤）' })
  await expect(d.getByLabel('委托限价')).toHaveCount(0)
  await d.getByLabel('模拟买一价').fill('3999')
  await d.getByLabel('模拟卖一价').fill('4000')
  await d.getByLabel('卖一手数').fill('2')
  await d.getByRole('button', { name: '加入批次' }).click()
  await expect(d).toContainText('市价余撤')
  await expect(d.getByLabel('盘口序号')).toHaveValue('2')
  const sent = page.waitForRequest(
    (req) => req.url().endsWith('/api/mandates/family') && req.method() === 'POST',
  )
  await d.getByRole('button', { name: '执行离线联验' }).click()
  expect((await sent).postDataJSON().orders[0]).toMatchObject({
    overnight: true,
    orderType: 'market',
    price: '',
    filled: 0,
    cancel: false,
    marketTop: { sequence: 1, ask: '4000', askLots: 2 },
  })
  await expect(d).toContainText('交易员未绑定该交易账户')
})
