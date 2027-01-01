import { expect, it } from 'vitest'
import {
  allowed,
  conditions,
  copy,
  fresh,
  price,
  matchedRule,
  normalize,
  pricing,
  canDiscount,
  usesAmounts,
} from './model'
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
  rule.scope = 'counter'
  expect(allowed(rule, user)).toBe(false)
  rule.scope = 'master'
  expect(allowed(rule, user)).toBe(false)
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

it('preserves the legacy exchange floor and company fee defaults when editing approved rules', () => {
  const margin = fresh('8001001', true)
  const fee = { ...margin, kind: 'fee' as const }
  expect(pricing(margin)).toBe('absolute')
  expect(copy(fee).pricing).toBe('add')
  expect(copy({ ...fee, scope: 'exchange' }).pricing).toBe('absolute')
  const fixed = { ...fee, pricing: 'absolute' as const, percent: '0.017', fixed: '0.11' }
  expect(price(fixed)).toContain('含交易所')
  expect(price({ ...margin, pricing: 'add', percent: '2' })).toContain('交易所 + 2%')
})
it('clears hidden amounts and tier selectors when switching pricing modes', () => {
  const rule = copy(fresh('8001001', true))
  Object.assign(rule, {
    kind: 'fee',
    fixed: '7',
    minimum: '1.50',
    discount: '4',
    rebate: '5',
    pricing: 'multiple',
    factor: '1.15000001',
    tierBasis: 'month',
    tiers: [{ lots: 10, percent: '2', fixed: '4' }],
  })
  normalize(rule)
  expect(canDiscount(rule)).toBe(true)
  expect(usesAmounts(rule)).toBe(false)
  expect(price(rule)).toBe('交易所 × 1.15000001 · CNY')
  expect(rule).toMatchObject({
    tiers: [],
    tierBasis: 'fill',
    fixed: '0',
    minimum: '0',
    discount: '4',
    rebate: '5',
  })
  rule.pricing = 'follow'
  normalize(rule)
  expect(rule).toMatchObject({ factor: '', discount: '0', rebate: '0' })
  expect(canDiscount(rule)).toBe(false)
  rule.scope = 'exchange'
  normalize(rule)
  expect(rule.pricing).toBe('absolute')
  expect(usesAmounts(rule)).toBe(true)
})
