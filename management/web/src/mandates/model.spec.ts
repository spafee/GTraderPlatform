import { expect, it } from 'vitest'
import { blank, splitCodes, policyIssue, policySummary } from './model'
it('粘贴的编号保持前导零，禁止市场全选与不完整的上下级范围', () => {
  expect(splitCodes('001234, 001234；000001\n010123')).toEqual(['001234', '000001', '010123'])
  const p = blank()
  expect(policyIssue(p)).toBe('')
  expect(policySummary(p)[0].after).toBe('禁止交易')
  p.markets = ['CFFEX']
  expect(policyIssue(p)).toContain('完整')
  p.contracts = ['*']
  p.products = ['*']
  expect(policyIssue(p)).toBe('')
  p.markets = ['*']
  expect(policyIssue(p)).toContain('不能用于交易所')
})
it('区分手工、平今和平仓，旧版权限保持明确提示', () => {
  const p = blank()
  p.markets = ['CFFEX']
  p.products = ['IF']
  p.contracts = ['IF2701']
  p.rights = ['closeToday']
  const summary = () => policySummary(p).map((x) => x.after)
  expect(summary()).toContain('禁止')
  expect(summary()).toContain('平今')
  expect(summary()).not.toContain('平仓')
  delete p.manual
  expect(summary()).toContain('允许（旧版规则）')
})

it('柜台限制严格匹配编号，不能用空名单或通配符代替授权', () => {
  const p = blank()
  expect(policySummary(p).map((x) => x.after)).toContain('沿用主账户市场路由')
  p.restrictCounters = true
  for (const list of [[], ['*'], ['001', '001'], ['ab c']]) {
    p.counters = list
    expect(policyIssue(p)).toContain('柜台账户')
  }
  p.counters = ['001', 'Ab01']
  expect(policyIssue(p)).toBe('')
  expect(policySummary(p).map((x) => x.after)).toContain('仅允许 001、Ab01')
  p.restrictCounters = false
  expect(policyIssue(p)).toContain('柜台账户')
})

it('普通平仓的今仓优先顺序须独立核准', () => {
  const p = blank()
  p.rights = ['close', 'todayFirst']
  expect(policyIssue(p)).toContain('平今权限')
  p.rights.push('closeToday')
  expect(policyIssue(p)).toBe('')
  expect(policySummary(p).map((x) => x.after)).toContain('优先平今')
})

it('账户数量上限区分未设置与非法零值，审批展示精确手数', () => {
  const p = blank()
  for (const value of ['0', '01', '-2', '1.2', '1e2', '1000000000']) {
    p.orderLots = value
    expect(policyIssue(p)).toContain('单笔')
  }
  p.orderLots = '999999999'
  p.dayLots = '12'
  expect(policyIssue(p)).toBe('')
  const summary = policySummary(p).map((x) => x.after)
  expect(summary).toContain('999999999 手')
  expect(summary).toContain('12 手')
  expect(summary).toContain('未设账户上限')
})
