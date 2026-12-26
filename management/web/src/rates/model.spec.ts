import { expect, it } from 'vitest'
import { allowed, conditions, copy, fresh, price, matchedRule } from './model'
it('keeps the original rate and tier amounts when copying a pending edit', () => {
  const source = fresh('000900719925474099', true)
  source.kind = 'fee'
  source.percent = '0.00000001'
  source.tiers = [{ lots: 10, percent: '0.00000100', fixed: '7.00000001' }]
  const next = copy(source)
  next.tiers[0].fixed = '0'
  expect(source.tiers[0].fixed).toBe('7.00000001')
  expect(price(source)).toContain('0.00000001%')
  expect(next.target).toBe('000900719925474099')
})
it('limits global review actions and describes both legs of spread margins', () => {
  const rule = fresh('', true)
  rule.mode = 'spread'
  rule.instrument = 'IF2701'
  rule.pair = 'IC2701'
  const user = { allAccounts: false, groups: ['自营交易'], accounts: [] }
  expect(allowed(rule, user)).toBe(false)
  expect(conditions(rule)).toContain('IF2701 · IC2701')
  expect(conditions(rule)).toContain('组合')
  rule.scope = 'group'
  rule.target = '量化策略'
  expect(allowed(rule, user)).toBe(false)
  rule.target = '自营交易'
  expect(allowed(rule, user)).toBe(true)
})

it('shows the matched account or category instead of unrelated exchange values in a mixed batch', () => {
  const first = fresh('', true),
    second = fresh('000900719925474099', true)
  second.kind = 'fee'
  const b = {
    id: '1',
    proposer: 'admin',
    at: '',
    reason: '演练',
    state: 'pending' as const,
    reviewer: '',
    reviewedAt: null,
    decisionReason: '',
    rules: [first, second],
  }
  expect(matchedRule(b, 'fee', '')).toBe(second)
  expect(matchedRule(b, '', second.target)).toBe(second)
  expect(matchedRule(b, '', '')).toBe(first)
  expect(b.rules[0]).toBe(first)
})
