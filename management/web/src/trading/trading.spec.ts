import { useSession } from '../session'
import { afterEach, expect, it, vi } from 'vitest'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import { createMemoryHistory, createRouter, type LocationQuery } from 'vue-router'
import { createPinia } from 'pinia'
import ElementPlus from 'element-plus'
import TradingPage from './TradingPage.vue'
import ObservedEvents from './ObservedEvents.vue'
import TradeTable from './TradeTable.vue'
import { parseRoute, routeQuery, endpoint, trace, titles, display, type Page, type Row } from './model'

const live = vi.hoisted(() => ({ refresh: () => {} }))
vi.mock('../live', () => ({
  useLiveRefresh(refresh: () => void) {
    live.refresh = refresh
    return { connected: false }
  },
}))
enableAutoUnmount(afterEach)
afterEach(() => vi.unstubAllGlobals())

function row(overrides: Partial<Row> = {}): Row {
  const fields = Object.fromEntries(Object.keys(titles).map((key) => [key, ''])) as Record<
    keyof typeof titles,
    string
  >
  return {
    ...fields,
    account: '0001234',
    day: '2026-12-25',
    cutoff: '1000',
    orderId: 'O-1',
    fillId: 'F-1',
    status: 'corrected',
    side: '买开',
    market: 'CFFEX',
    product: 'IF',
    contract: 'IF2701',
    at: '2026-12-25T05:02:00.135700Z',
    rawPrice: '4130.7',
    quantity: '1',
    price: '4130.8',
    ...overrides,
  }
}
function result(items: Row[]): Page {
  return {
    source: 'simulation',
    day: '2026-12-25',
    page: 1,
    size: 20,
    asOf: '2026-12-25T07:00:00Z',
    cutoff: '1000',
    complete: false,
    total: items.length,
    items,
    summary: { quantity: '1', filled: '', canceled: '', pending: 0, abnormal: 0, differences: 0 },
  }
}

it('preserves exact filters, identifiers, day, page and Beijing boundaries across links', () => {
  const view = parseRoute({
    kind: 'fills',
    account: '0001234',
    group: '自营交易',
    fill: 'F-1',
    source: 'platform',
    page: '2',
    from: '2026-12-25T09:30',
    to: '2026-12-25T09:30:01',
  })
  expect(parseRoute(routeQuery(view))).toEqual(view)
  const url = new URL(endpoint(view), 'https://local.invalid')
  expect(url.pathname).toBe('/api/trading/fills')
  expect(Object.fromEntries(url.searchParams)).toMatchObject({
    account: '0001234',
    source: 'platform',
    page: '2',
    group: '自营交易',
    day: '2026-12-25',
    from: '2026-12-25T09:30:00+08:00',
    to: '2026-12-25T09:30:01+08:00',
  })
  expect(display('fills', row(), 'at')).toBe('2026-12-25 13:02:00.135700')
})
it.each<LocationQuery>([
  { source: 'invalid' },
  { source: ['simulation', 'platform'] },
  { account: ['0001234', '0001235'] },
  { source: 'platform', venue: 'external' },
  { side: '平仓' },
  { day: '2026-02-29' },
  { status: 'corrected' },
  { from: '2026-12-25T33:00' },
  { from: '2026-12-25T14:00', to: '2026-12-25T12:00' },
])('blocks invalid query %o', (query) => {
  expect(endpoint(parseRoute(query))).toBe('')
})
it('uses a single order identity for lifecycle and retains the scoped subset for opening lots', () => {
  const fills = parseRoute({
    kind: 'fills',
    source: 'platform',
    q: 'pair',
    status: 'corrected',
    fill: 'F-1',
    from: '2026-12-25T11:00',
    page: '3',
  })
  const next = trace(fills, row())!
  expect(routeQuery(next)).toEqual({
    kind: 'events',
    source: 'platform',
    day: '2026-12-25',
    account: '0001234',
    order: 'O-1',
  })
  expect(trace(next, row())).toBeUndefined()
  expect(trace(fills, row({ day: '2026-12-24' }))).toBeUndefined()
  const positions = parseRoute({
    kind: 'positions',
    venue: 'external',
    strategy: 'Stat',
    q: 'strategy',
    order: 'O-1',
  })
  const lots = trace(positions, row({ side: '空' }))!
  expect(routeQuery(lots)).toMatchObject({
    kind: 'details',
    contract: 'IF2701',
    account: '0001234',
    market: 'CFFEX',
    product: 'IF',
    side: '卖开',
    venue: 'external',
    strategy: 'Stat',
    q: 'strategy',
    order: 'O-1',
  })
  expect(trace(positions, row({ side: '' }))).toBeUndefined()
})
it('shows a reversed fill with no effective price, preserves raw values and links to original order', async () => {
  const view = parseRoute({ kind: 'fills', status: 'reversed', fill: 'F-1' })
  const data = result([row({ status: 'reversed', quantity: '0', price: '', rawQuantity: '2' })])
  const table = mount(TradeTable, { props: { view, data }, global: { plugins: [ElementPlus] } })
  expect(table.findAll('tbody td').map((cell) => cell.text())).toEqual(
    expect.arrayContaining(['已冲销', '0', '不可用', '2', '4130.7']),
  )
  await table.findAll('button')[1].trigger('click')
  expect(table.emitted('trace')).toEqual([[trace(view, data.items[0])]])
  await table.setProps({
    view: parseRoute({ kind: 'reconciliation' }),
    data: result([row({ status: 'extra' })]),
  })
  expect(table.text()).toContain('缺内部')
  expect(table.text()).not.toContain('追踪')
})
it('refetches the selected platform query on notification and never substitutes another source', async () => {
  const router = createRouter({
    history: createMemoryHistory(),
    routes: [{ path: '/trading', component: TradingPage }],
  })
  await router.push('/trading?source=platform&account=0001234')
  const requested: string[] = []
  const replies = [
    result([row()]),
    { ...result([]), source: 'platform' },
    { ...result([row({ orderId: 'P-1', day: '2026-12-24' })]), source: 'platform', day: '2026-12-24' },
  ]
  vi.stubGlobal('BroadcastChannel', undefined)
  vi.stubGlobal(
    'fetch',
    vi.fn(async (url: string) => {
      if (!url.startsWith('/api/trading/')) return Response.json({ groups: [], items: [] })
      requested.push(url)
      return Response.json(replies.shift())
    }),
  )
  const page = mount(TradingPage, { global: { plugins: [router, createPinia(), ElementPlus] } })
  await flushPromises()
  expect(page.text()).toContain('返回来源或日期不符')
  expect(page.text()).not.toContain('O-1')
  live.refresh()
  await flushPromises()
  expect(requested[1]).toEqual(requested[0])
  expect(requested[1]).toContain('source=platform')
  expect(page.text()).toContain('没有匹配的平台交易记录')
  live.refresh()
  await flushPromises()
  expect(page.text()).toContain('返回来源或日期不符')
  expect(page.text()).not.toContain('P-1')
})

it('keeps the requested account visible during one refresh, then clears any invalid scope or error', async () => {
  const router = createRouter({
    history: createMemoryHistory(),
    routes: [{ path: '/trading', component: TradingPage }],
  })
  await router.push('/trading?kind=fills&account=0001234&status=corrected')
  let respond: (response: Response) => void
  let initial = true
  vi.stubGlobal('BroadcastChannel', undefined)
  vi.stubGlobal(
    'fetch',
    vi.fn(async (url: string) => {
      if (!url.startsWith('/api/trading/')) return Response.json({ items: [], groups: [] })
      if (initial) {
        initial = false
        return Response.json(result([row()]))
      }
      return new Promise<Response>((resolve) => {
        respond = resolve
      })
    }),
  )
  const page = mount(TradingPage, { global: { plugins: [router, createPinia(), ElementPlus] } })
  await flushPromises()
  expect(page.get('tbody').text()).toContain('O-1')
  live.refresh()
  await flushPromises()
  expect(page.get('tbody').text()).toContain('O-1')
  respond!(Response.json(result([row({ account: '0001235', orderId: 'O-2' })])))
  await flushPromises()
  expect(page.get('tbody').text()).toBe('')
  expect(page.text()).toContain('超出查询范围')
  live.refresh()
  await flushPromises()
  respond!(Response.json(result([row()])))
  await flushPromises()
  expect(page.get('tbody').text()).toContain('O-1')
  await router.replace('/trading?kind=fills&account=0001235&status=corrected')
  await flushPromises()
  expect(page.get('tbody').text()).toBe('')
  respond!(Response.json({ error: '范围不可用' }, { status: 403 }))
  await flushPromises()
  expect(page.get('tbody').text()).toBe('')
  expect(page.text()).toContain('范围不可用')
})

it('keeps whole-run receipt totals distinct from filtered evidence and missing legacy data', async () => {
  const data = {
    configured: true,
    run: 'offline',
    cut: 'c1',
    items: [],
    total: 0,
    differences: 0,
    frozen: true,
    confirmed: 2,
    segments: 4,
  }
  const summary = {
    basis: 'segment_projection',
    orders: '320',
    fills: '428',
    unknown: '1',
    conflicts: '1',
    frozen_lots: '9007199254740993',
    unsettled_lots: '160',
  }
  const replies = [{ configured: false }, { ...data, summary }, { ...data, summary: null }]
  vi.stubGlobal(
    'fetch',
    vi.fn(async () => Response.json(replies.shift())),
  )
  const page = mount(ObservedEvents, { global: { plugins: [createPinia(), ElementPlus] } })
  await flushPromises()
  await page
    .findAll('button')
    .find((b) => b.text() === '独立核账')!
    .trigger('click')
  await flushPromises()
  for (const text of [
    '此筛选 0 行',
    '委托 320 笔',
    '成交记录 428 条',
    '回执未知 1 段',
    '回执冲突 1 段',
    '在途冻结 9007199254740993 手',
    '未决成交 160 手',
    '未决冻结',
  ]) {
    expect(page.text()).toContain(text)
  }
  await page.get('form').trigger('submit')
  await flushPromises()
  expect(page.text()).toContain('此批次无分段汇总')
  expect(page.text()).not.toContain('未决成交')
})

it('filters extra corrections without assigning a receipt, account or effective fill', async () => {
  const correction = {
    kind: 'correction',
    day: '20261224',
    generation: '7',
    book: '301',
    venue: '7',
    venue_session: '107',
    execution: '15',
    correction: '42',
    change: 'reverse',
    prior: '0',
    revision: '1',
    source_sequence: '9007199254740993',
  }
  const extra = {
    ...correction,
    comparison: 'extra',
    sequence: '-9007199254740993',
    observed_sequence: '56',
    account: '',
    reported_account: '99',
  }
  const replaced = {
    ...extra,
    sequence: '-1',
    observed_sequence: '55',
    change: 'replace',
    account: '11',
    lots: '2',
    price_ticks: '99',
  }
  const data = { configured: true, run: 'offline', cut: 'c1', confirmed: 1, segments: 1 }
  const events = { ...data, items: [{ ...correction, sequence: '56', account: '99' }] }
  const evidence = { ...data, items: [replaced, extra], total: 3, differences: 3, more: true }
  const effective = {
    kind: 'effective',
    sequence: '1',
    original: '1',
    original_ticks: '88',
    ticks: '89',
    lots: '1',
    receipt: 'confirmed',
    cut: '22',
    comparison: 'matched',
    correction: '41',
  }
  const replies = [
    events,
    { ...data, items: [effective] },
    evidence,
    { ...evidence, items: [], more: false },
    events,
  ]
  const fetch = vi.fn(async (_path: string) => Response.json(replies.shift()))
  vi.stubGlobal('fetch', fetch)
  const page = mount(ObservedEvents, { global: { plugins: [createPinia(), ElementPlus] } })
  const click = async (text: string) => {
    await page
      .findAll('button')
      .find((b) => b.text() === text)!
      .trigger('click')
    await flushPromises()
  }
  await flushPromises()
  expect(page.get('option[value="correction"]').text()).toBe('成交更正')
  await click('独立核账')
  expect(page.get('tbody').text()).toContain('原 1 手 × 88 跳 → 1 手 × 89 跳 · 更正号 41')
  expect(page.get('option[value="correction"]').text()).toBe('多余更正')
  expect(page.get('option[value="effective"]').text()).toBe('有效成交')
  await page.get('select').setValue('correction')
  await page.get('input[type="checkbox"]').setValue(true)
  await page.get('form').trigger('submit')
  await flushPromises()
  const request = () => new URL(fetch.mock.calls.at(-1)![0], 'https://local.invalid')
  expect(request().pathname).toBe('/api/monitor/evidence')
  expect(Object.fromEntries(request().searchParams)).toMatchObject({
    kind: 'correction',
    differences: '1',
  })
  const [replace, reverse] = page.findAll('tbody tr')
  expect(replace.findAll('td')[2].text()).toBe('11')
  expect(replace.text()).toContain('替换为 2 手 × 99 跳')
  expect(reverse.findAll('td')[2].text()).toBe('未解析')
  for (const text of [
    '多余更正',
    '— / — / 多余观测',
    '冲销',
    '更正号 42',
    '修订 0 → 1',
    '会话 107',
    '策略簿 301',
    '来源序号 9007199254740993',
    '观测序号 56',
  ]) {
    expect(reverse.text()).toContain(text)
  }
  expect(page.get('tbody').text()).not.toMatch(/undefined|已确认|有效成交/)
  await click('下一页')
  expect(page.text()).toContain('此筛选范围无核账记录')
  expect(Object.fromEntries(request().searchParams)).toMatchObject({
    before: extra.sequence,
    cut: data.cut,
    kind: 'correction',
    differences: '1',
  })
  await click('观测记录')
  expect(request().pathname).toBe('/api/monitor/events')
  expect(Object.fromEntries(request().searchParams)).toMatchObject({ kind: '', differences: '0' })
  expect(page.get('tbody').text()).toContain('成交更正')
  expect(page.get('tbody tr').findAll('td')[2].text()).toBe('未解析')
  expect(page.text()).not.toContain('多余更正')
})

it('keeps checked transactions separate from management accounts and traces the same segment', () => {
  const base = { source: 'run', day: '2026-12-24', account: '10', term: '1', cutoff: '1000' }
  const view = parseRoute({ ...base, kind: 'positions', side: '多' })
  expect(endpoint(view)).toContain('account=10')
  expect(endpoint(parseRoute({ ...base, source: 'platform' }))).toBe('')
  expect(endpoint(parseRoute({ ...base, group: '测试' }))).toBe('')
  const position = row({ ...base, market: '7', contract: '99', side: '多', status: 'matched' })
  const detail = trace(view, position)!
  expect(routeQuery(detail)).toEqual({ ...base, kind: 'details', market: '7', contract: '99' })
  const order = trace(detail, { ...position, orderId: '902' })!
  expect(routeQuery(order)).toEqual({
    ...base,
    kind: 'events',
    market: '7',
    contract: '99',
    order: '902',
  })
})

it('defaults to the checked trading source and resets the selected account when switching sources', async () => {
  const router = createRouter({
    history: createMemoryHistory(),
    routes: [{ path: '/trading', component: TradingPage }],
  })
  await router.push('/trading')
  const calls: string[] = []
  vi.stubGlobal('BroadcastChannel', undefined)
  vi.stubGlobal(
    'fetch',
    vi.fn(async (path: string) => {
      calls.push(path)
      if (!path.startsWith('/api/trading/')) return Response.json({ items: [], groups: [] })
      return Response.json({
        ...result([row({ account: '10', term: '1', orderId: '902', status: 'filled' })]),
        source: 'run',
      })
    }),
  )
  const pinia = createPinia()
  useSession(pinia).user = {
    dataProfile: 'runtime',
    businessDay: '2026-12-25',
    role: 'admin',
    username: 'admin',
    allAccounts: true,
    accounts: [],
    groups: [],
    permissions: [],
  }
  const page = mount(TradingPage, { global: { plugins: [router, pinia, ElementPlus] } })
  await flushPromises()
  expect(page.text()).toContain('902')
  expect(page.text()).not.toContain('持续交易观测')
  expect(calls).toContain('/api/run/accounts?q=')
  expect(calls).not.toContain('/api/account-directory')
  await router.replace('/trading?source=run&account=10')
  await flushPromises()
  await page.get('[aria-label="交易来源"]').setValue('platform')
  await flushPromises()
  expect(router.currentRoute.value.query.source).toBe('platform')
  expect(router.currentRoute.value.query.account).toBeUndefined()
  expect(page.text()).not.toContain('902')
})

it('keeps the checked session and segment when following a correction to its order', () => {
  const scope = {
    source: 'run',
    day: '2026-12-25',
    term: '7',
    generation: '5',
    cutoff: '56',
    session: '9007199254740993',
  }
  const v = parseRoute({ ...scope, kind: 'changes', correction: '99' })
  expect(endpoint(v)).toContain('correction=99')
  const target = trace(
    v,
    row({ ...scope, account: '10', orderId: '12', fillId: '55', market: '7', contract: '100' }),
  )!
  expect(routeQuery(target)).toEqual({
    ...scope,
    kind: 'events',
    account: '10',
    market: '7',
    contract: '100',
    order: '12',
  })
  expect(endpoint(parseRoute({ ...scope, kind: 'positions' }))).toBe('')
  expect(endpoint(parseRoute({ ...scope, kind: 'fills', session: '1.2' }))).toBe('')
})
