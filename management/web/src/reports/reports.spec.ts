import { afterEach, expect, it, vi } from 'vitest'
import { effectScope } from 'vue'
import ElementPlus from 'element-plus'
import { createPinia } from 'pinia'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import { useSession } from '../session'
import {
  copy,
  display,
  drill,
  fresh,
  issue,
  points,
  signature,
  type Column,
  type Kind,
  type Request,
  type Result,
} from './model'
import { useReportQuery } from './useQuery'
import ReportsPage from './ReportsPage.vue'
import ReportJobs from './ReportJobs.vue'
import ReportPlans from './ReportPlans.vue'

enableAutoUnmount(afterEach)
afterEach(() => vi.unstubAllGlobals())
const col = (key: string): Column => ({ key, label: key, note: '', unit: '' })
const kind: Kind = {
  key: 'daily',
  label: '账户日报',
  note: '仅样本',
  dimensions: ['period', 'account', 'group', 'currency'].map(col),
  metrics: [col('equity')],
  defaultGroups: ['period', 'account', 'currency'],
  defaultMetric: 'equity',
}
const row = {
  period: '2026-12-25',
  account: '0001234',
  currency: 'CNY',
  equity: '9007199254740993.01000000',
}
const result: Result = {
  items: [row],
  columns: [...kind.defaultGroups.map(col), ...kind.metrics],
  page: 1,
  size: 20,
  revision: 'daily-v1',
  total: 1,
  note: kind.note,
}
it('keeps exact decimal strings, unknowns and zero distinct and charts one currency at a time', () => {
  expect(display(kind, 'account', row.account)).toBe('0001234')
  expect(display(kind, 'updatedAt', '2026-12-24T20:00:11.001200Z')).toBe(
    '2026-12-25 04:00:11.001200 北京时间',
  )
  expect(display(kind, 'equity', row.equity)).toBe('9,007,199,254,740,993.01000000')
  expect(display(kind, 'equity', '')).toBe('不可用')
  expect(display(kind, 'equity', '0.00')).toBe('0.00')
  const q = fresh(kind)
  const records = [row, { ...row, currency: 'USD', equity: '5.50' }, { ...row, equity: '' }]
  const series = points(q, records, 'equity', 'CNY')
  expect(series[0].axisLabel).toBe('2026-12-25\n0001234')
  expect(series.map((point) => point.value)).toEqual([row.equity, ''])
  expect(points(q, records, 'equity', '')).toEqual([])
  expect(points({ ...q, detail: true }, records, 'equity', 'CNY')).toEqual([])
})
it('limits inclusive day ranges, pins the currency, and never expands an incomplete drill down', () => {
  const q = {
    ...fresh(kind),
    from: '2024-01-01',
    to: '2024-12-31',
    filters: { account: row.account, group: ' 自营交易 ', period: '' },
  }
  expect(issue(copy(q), kind)).toBe('')
  expect(issue({ ...q, to: '2025-01-01' }, kind)).toContain('366')
  expect(issue({ ...q, to: '2024-02-30' }, kind)).toContain('起止')
  expect(issue({ ...q, period: 'week' }, kind)).toContain('周期')
  expect(issue({ ...q, groups: ['account'] }, kind)).toContain('币种')
  expect(issue({ ...q, groups: ['account', 'account', 'currency'] }, kind)).toContain('不同维度')
  const prior = signature(q)
  expect(drill(q, { ...row, period: '' })).toBeUndefined()
  expect(drill(q, { ...row, account: '0001235' })).toBeUndefined()
  const next = drill(q, { ...row, period: '2024-02-29' })!
  expect(next.detail).toBe(true)
  expect(next.filters).toEqual({
    group: '自营交易',
    account: '0001234',
    currency: 'CNY',
    period: '2024-02-29',
  })
  expect(signature(q)).toBe(prior)
})
it('ignores superseded responses and rejects pages from a different data version', async () => {
  const scope = effectScope()
  const { applied, result: visible, error } = scope.run(useReportQuery)!
  let release!: (r: Response) => void
  const request = vi
    .fn()
    .mockReturnValueOnce(
      new Promise<Response>((resolve) => {
        release = resolve
      }),
    )
    .mockResolvedValueOnce(Response.json(result))
    .mockResolvedValueOnce(Response.json({ ...result, page: 2, revision: 'daily-v2' }))
  vi.stubGlobal('fetch', request)
  try {
    const first = { query: fresh(kind), revision: '', page: 1 }
    applied.value = first
    applied.value = { ...first, query: { ...first.query, from: '2026-12-25' } }
    await flushPromises()
    expect(request.mock.calls[0][1].signal.aborted).toBe(true)
    release(Response.json({ ...result, revision: 'old' }))
    await flushPromises()
    expect(visible.value?.revision).toBe('daily-v1')
    applied.value = { ...applied.value, page: 2, revision: 'daily-v1' }
    await flushPromises()
    expect(visible.value).toBeUndefined()
    expect(error.value).toContain('报表版本')
  } finally {
    scope.stop()
  }
})
it('disables stale actions on edited filters and uses the same revision to dive and return', async () => {
  vi.stubGlobal('BroadcastChannel', undefined)
  const queries: Request[] = []
  vi.stubGlobal(
    'fetch',
    vi.fn(async (path: string, init: RequestInit) => {
      if (path === '/api/reports/options')
        return Response.json({ kinds: [kind], groups: ['自营交易'], canExport: true })
      if (path.startsWith('/api/accounts?')) return Response.json({ items: [], total: 0 })
      if (path !== '/api/reports/query') throw new Error(path)
      queries.push(JSON.parse(String(init.body)))
      return Response.json(result)
    }),
  )
  const pinia = createPinia()
  useSession(pinia).user = {
    role: 'viewer',
    username: 'viewer',
    accounts: [],
    groups: [],
    permissions: ['report.read', 'accounts.read'],
    allAccounts: true,
  }
  const wrapper = mount(ReportsPage, {
    global: { plugins: [pinia, ElementPlus], stubs: { ReportChart: true } },
  })
  await flushPromises()
  const button = (text: string) => wrapper.findAll('button').find((b) => b.text() === text)!
  expect(wrapper.text()).toContain('9,007,199,254,740,993.01000000')
  expect(wrapper.text()).not.toContain('导出 Excel')
  expect(wrapper.text()).not.toContain('任务中心')
  await wrapper.get('input[aria-label="报表起始日"]').setValue('2026-12-10')
  expect(button('下钻').attributes('disabled')).toBeDefined()
  await button('撤销改动').trigger('click')
  await button('下钻').trigger('click')
  await flushPromises()
  expect(queries[1]).toMatchObject({
    revision: 'daily-v1',
    query: { detail: true, filters: { period: row.period, currency: 'CNY', account: row.account } },
  })
  expect(wrapper.get('table').attributes('aria-label')).toBe('账户日报明细')
  await button('返回上级汇总').trigger('click')
  await flushPromises()
  expect(queries[2]).toEqual({ ...queries[0], revision: 'daily-v1' })
})
it('guards duplicate Excel jobs when a version changes and blocks expired downloads', async () => {
  const query = fresh(kind)
  const job = { id: '120', state: 'expired', query, rows: 0, createdAt: '2026-12-20T10:00:00Z' }
  const request = vi
    .fn()
    .mockResolvedValueOnce(Response.json({ error: '报表已变化' }, { status: 409 }))
    .mockResolvedValueOnce(Response.json({ items: [job] }))
  vi.stubGlobal('fetch', request)
  const wrapper = mount(ReportJobs, {
    props: { kinds: [kind], source: { query, result } },
    global: { plugins: [ElementPlus], stubs: { teleport: true } },
  })
  await flushPromises()
  const button = (text: string) => wrapper.findAll('button').find((b) => b.text() === text)!
  const confirm = button('确认生成')
  await Promise.all([confirm.trigger('click'), confirm.trigger('click')])
  await flushPromises()
  expect(request).toHaveBeenCalledOnce()
  expect(JSON.parse(request.mock.calls[0][1].body)).toEqual({ query, revision: 'daily-v1' })
  expect(wrapper.text()).toContain('报表已变化')
  expect(wrapper.text()).not.toContain('确认生成')
  await button('查看任务中心').trigger('click')
  await flushPromises()
  expect(wrapper.text()).toContain('已过期')
  expect(wrapper.text()).not.toContain('下载 Excel')
})
it('permits fixing a duplicate plan name but will not replay a write with an unknown outcome', async () => {
  const query = fresh(kind)
  const request = vi
    .fn()
    .mockResolvedValueOnce(Response.json({ items: [] }))
    .mockResolvedValueOnce(Response.json({ error: '名称已存在' }, { status: 409 }))
    .mockRejectedValueOnce(new TypeError('offline'))
  vi.stubGlobal('fetch', request)
  const wrapper = mount(ReportPlans, {
    props: { kinds: [kind], query },
    global: { plugins: [ElementPlus], stubs: { teleport: true } },
  })
  await flushPromises()
  const input = () => wrapper.get('input[aria-label="方案名称"]')
  await input().setValue('日报')
  await wrapper.get('form').trigger('submit')
  await flushPromises()
  expect(wrapper.text()).toContain('名称已存在')
  expect(input().attributes('disabled')).toBeUndefined()
  await input().setValue(' 跨组日报 ')
  await wrapper.get('form').trigger('submit')
  await flushPromises()
  expect(JSON.parse(request.mock.calls[2][1].body)).toEqual({ name: '跨组日报', query })
  expect(wrapper.text()).toContain('操作结果未知')
  expect(input().attributes('disabled')).toBeDefined()
  await wrapper.get('form').trigger('submit')
  expect(request).toHaveBeenCalledTimes(3)
})
