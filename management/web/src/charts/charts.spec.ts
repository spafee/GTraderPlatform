import { mount } from '@vue/test-utils'
import { afterEach, expect, it, vi } from 'vitest'
import MetricsStrip from './MetricsStrip.vue'
import DistributionPanel from './DistributionPanel.vue'
import TrendPanel from './TrendPanel.vue'

const trend = [
  { date: '2026-12-24', equity: '100.02', pnl: '0', margin: '0', available: '100.02' },
  { date: '2026-12-25', equity: '100.00', pnl: '-0.02', margin: '12.5', available: '87.50' },
]

afterEach(() => vi.unstubAllGlobals())

it('uses exact money and distinguishes zero balances from unavailable percentages', () => {
  const summary = { equity: '0', margin: '0', available: '0', pnl: '0', fee: '0', risk: null }
  const metrics = mount(MetricsStrip, { props: { summary, trend: [] } })
  const cards = metrics.findAll('article')
  expect(cards[0]!.text()).toContain('0.00')
  expect(cards[0]!.text()).toContain('—')
  expect(cards[2]!.text()).toContain('—')
  expect(cards[3]!.text()).toContain('—')
  expect(metrics.text()).not.toContain('NaN')
})

it('shows the prior session as a snapshot and preserves the sign of a loss', () => {
  const summary = { ...trend[1]!, risk: '12.5', fee: '0.04' }
  const metrics = mount(MetricsStrip, { props: { summary, trend } })
  expect(metrics.text()).toContain('100.02')
  expect(metrics.text()).toContain('-0.02')
  expect(metrics.text()).toContain('12.50%')
  expect(metrics.text()).toContain('87.5%')
})

it('drills into a group by name with exact decimal readouts in statistics', async () => {
  const groups = [
    { group: '甲', equity: '9007199254740993.99', count: 4 },
    { group: '乙', equity: '9007199254740993.99', count: 1 },
  ]
  const panel = mount(DistributionPanel, { props: { groups } })
  expect(panel.text()).toContain('50.0%')
  await panel.findAll('button')[1]!.trigger('click')
  expect(panel.emitted('select')).toEqual([['乙']])
  await panel.setProps({ stats: true })
  expect(panel.text()).toContain('9,007,199,254,740,993.99')
  await panel.setProps({ stats: false, groups: [{ group: '乙', equity: '0', count: 1 }] })
  expect(panel.text()).toContain('0.00')
  expect(panel.text()).not.toContain('%')
})

it('exposes daily values by keyboard, emits range changes and clears unavailable data', async () => {
  vi.stubGlobal(
    'ResizeObserver',
    class {
      observe() {}
      disconnect() {}
    },
  )
  const panel = mount(TrendPanel, { props: { trend, days: 30, stats: true } })
  const chart = panel.get('[role=slider]')
  expect(chart.attributes('aria-valuetext')).toContain('-0.02')
  await chart.trigger('keydown', { key: 'ArrowLeft' })
  expect(chart.attributes('aria-valuetext')).toContain('100.02')
  const button = (label: string) => panel.findAll('button').find((b) => b.text() === label)!
  await button('每日盈亏').trigger('click')
  expect(button('每日盈亏').attributes('aria-pressed')).toBe('true')
  expect(panel.emitted('update:profit')).toEqual([[true]])
  await button('90日').trigger('click')
  expect(panel.emitted('range')).toEqual([[90]])
  await panel.setProps({ trend: [] })
  expect(panel.text()).toContain('暂无趋势数据')
  expect(chart.attributes('aria-valuetext')).toBe('')
  panel.unmount()
})

it('distinguishes the current page from all accounts and opens the correct sorted ID', async () => {
  const panel = mount(DistributionPanel, {
    props: {
      stats: true,
      groups: [{ group: '自营交易', equity: '51', count: 3 }],
      items: [
        { group: '自营交易', name: '同名户', equity: '9', id: '0000001' },
        { group: '自营交易', name: '同名户', equity: '40', id: '0000002' },
      ],
    },
  })
  expect(panel.get('h2').text()).toBe('本页账户权益')
  await panel.get('button').trigger('click')
  expect(panel.emitted('account')).toEqual([['0000002']])
  expect(panel.emitted('select')).toBeUndefined()
})

it('retains the original palette and stable colors for new account groups', async () => {
  const groups = ['自营交易', '量化策略', '资产管理', '套利对冲', '机构一', '机构二'].map((group) => ({
    group,
    equity: '20.00',
    count: 1,
  }))
  const panel = mount(DistributionPanel, { props: { groups } })
  const strokes = () => panel.findAll('circle').map((c) => c.attributes('stroke'))
  expect(strokes().slice(0, 4)).toEqual(['#356afa', '#22b5a2', '#8e77f6', '#f5af55'])
  const additional = strokes().slice(4)
  expect(new Set(additional).size).toBe(2)
  await panel.setProps({ groups: groups.slice(4).reverse() })
  expect(strokes()).toEqual(additional.reverse())
})

it('keeps segment amounts, tiny margin ratios and native units separate from CNY', () => {
  const summary = {
    equity: '999999999999840',
    margin: '8000',
    available: '999999999991840',
    pnl: '-160',
    fee: '160',
    risk: '0.0000000008',
  }
  const metrics = mount(MetricsStrip, { props: { summary, trend: [], runtime: true } })
  expect(metrics.text()).toContain('0.0000000008%')
  expect(metrics.text()).toContain('本段余额变动')
  expect(metrics.attributes('aria-label')).toContain('原始最小单位')
  expect(metrics.text()).not.toContain('盈亏')
})
