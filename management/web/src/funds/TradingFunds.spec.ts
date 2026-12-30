import { afterEach, it, expect, vi } from 'vitest'
import { mount, enableAutoUnmount, flushPromises } from '@vue/test-utils'
import { createPinia } from 'pinia'
import { createMemoryHistory, createRouter } from 'vue-router'
import ElementPlus from 'element-plus'
import { useSession } from '../session'
import FundsPage from './FundsPage.vue'
import LedgerPage from '../ledger/LedgerPage.vue'
import ReconcilePage from '../reconcile/ReconcilePage.vue'

enableAutoUnmount(afterEach)
afterEach(() => vi.unstubAllGlobals())
const record = {
  account: '10',
  term: '1',
  day: '20261224',
  cut: '342',
  balance: '999999999999840',
  available: '999999999991840',
}
async function open(
  page: 'funds' | 'ledger' | 'reconcile',
  role: 'viewer' | 'admin' | 'operator' = 'admin',
) {
  const calls: string[] = []
  vi.stubGlobal('fetch', async (path: string) => {
    calls.push(path)
    const query = new URL(path, 'http://localhost').searchParams
    if (path.startsWith('/api/run/business?'))
      return Response.json({
        columns: [
          '交易日',
          '交易账户',
          '交易段',
          '截止',
          '委托号',
          '手续费',
          '名义金额',
          '冻结保证金',
          '已用保证金',
          '冻结手续费',
        ],
        items: [['2026-12-24', '10', '1', '342', '902', '4', '19800', '0', '200', null]],
        cut: 'run-1',
        next: query.get('after') === '0' ? 52 : 0,
      })
    if (path.startsWith('/api/run/records?'))
      return Response.json({
        items: [
          {
            record: { ...record, fee_delta: null, margin_delta: '0', available_delta: '-1' },
            comparison: 'missing',
          },
        ],
        next: 0,
        frozen: true,
      })
    return Response.json({ items: [], groups: [], totals: [], total: 0 })
  })
  const pinia = createPinia()
  useSession(pinia).user = {
    role,
    username: role,
    dataProfile: 'runtime',
    businessDay: '2026-12-24',
    groups: [],
    accounts: [],
    allAccounts: true,
    permissions: ['funds.read', 'accounts.read', 'trades.read'],
  }
  const router = createRouter({
    history: createMemoryHistory(),
    routes: [{ path: '/:page', component: FundsPage }],
  })
  await router.push('/' + page + '?q=10&term=1')
  const component = { funds: FundsPage, ledger: LedgerPage, reconcile: ReconcilePage }[page]
  const wrapper = mount(component, {
    props: { page, admin: role === 'admin' },
    global: { plugins: [ElementPlus, pinia, router] },
  })
  await flushPromises()
  return { wrapper, calls }
}

it('keeps trading IDs out of applications and links to costs by account and segment', async () => {
  const { wrapper, calls } = await open('funds')
  const table = wrapper.get('table[aria-label="交易账户余额"]')
  expect(table.text()).toContain('999,999,999,991,840')
  expect(table.get('a').attributes('href')).toBe('/ledger?q=10&term=1')
  expect(wrapper.get('table[aria-label="资金申请"]')).toBeTruthy()
  expect(wrapper.text()).toContain('发起资金申请')
  expect(calls.some((p) => p.includes('funds/requests?account=&'))).toBe(true)
  expect(calls.some((p) => p.includes('funds/balances'))).toBe(false)
})
it('restricts runtime viewers to trading balances and leaves operators with management workflows', async () => {
  const viewer = await open('funds', 'viewer')
  expect(viewer.calls).toEqual([
    '/api/run/records?kind=funds&account=10&term=1&after=0&cut=&basis=business',
  ])
  expect(viewer.wrapper.find('a').exists()).toBe(false)
  const operator = await open('funds', 'operator')
  expect(operator.calls.some((p) => p.includes('/run/'))).toBe(false)
  expect(operator.wrapper.find('table[aria-label="资金申请"]').exists()).toBe(true)
})
it('displays costs by column name and pins paging to the original cutoff', async () => {
  const { wrapper, calls } = await open('ledger')
  const table = wrapper.get('table[aria-label="逐单费用与占用"]')
  expect(
    table
      .findAll('td')
      .map((d) => d.text())
      .slice(0, 10),
  ).toEqual(['2026-12-24', '10', '1', '342', '902', '19,800', '4', '200', '0', '不可用'])
  expect(wrapper.find('table[aria-label="资金变动明细"]').exists()).toBe(true)
  await wrapper
    .findAll('button')
    .find((b) => b.text() === '下一页')!
    .trigger('click')
  await flushPromises()
  expect(calls.at(-1)).toContain('page=ledger&account=10&term=1&after=52&cut=run-1')
  expect(wrapper.text()).toContain('第 2 页')
  await wrapper.get('input[aria-label="交易段筛选"]').setValue('2')
  await flushPromises()
  expect(calls.at(-1)).toContain('term=2&after=0&cut=')
})
it('distinguishes missing evidence from exact zero while keeping the statement workflow', async () => {
  const { wrapper, calls } = await open('reconcile')
  expect(calls.some((p) => p.includes('records?kind=capital&'))).toBe(true)
  const table = wrapper.get('table[aria-label="逐户资金差额"]')
  expect(
    table
      .findAll('td')
      .map((d) => d.text())
      .slice(4, 8),
  ).toEqual(['资料缺失', '不可用', '0', '-1'])
  expect(wrapper.text()).toContain('保留冻结')
  expect(wrapper.text()).toContain('录入对账单')
  expect(wrapper.find('table[aria-label="资金对账历史"]').exists()).toBe(true)
})
