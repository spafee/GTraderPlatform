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
