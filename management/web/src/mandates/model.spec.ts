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
