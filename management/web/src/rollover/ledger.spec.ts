import { describe, expect, it } from 'vitest'
import { bindingIssue, decimalLabel, matchesTariffs } from './ledger'
const binding = { account: '000900719925474099', contract: 'IF2701', fillPrice: '4002.4' }
const day = '2026-12-25'
const current = {
  ...binding,
  day,
  version: '9876543210987654321',
  currency: 'CNY',
  priceRevision: '1',
  opening: '100000.00',
  mark: '4002.4',
  settlementMargin: '1.20',
  riskMargin: '1.20',
  openFee: '0.01',
  closeTodayFee: '0.03',
  closeYesterdayFee: '0.00',
  marginSource: '1',
  feeSource: '2',
}
const next = { ...current, day: '2026-12-28', version: '9876543210987654322' }
describe('逐日结算数据', () => {
  it('keeps full decimal precision and distinguishes zero and missing values', () => {
    expect(decimalLabel('0.00')).toBe('0.00')
    expect(decimalLabel('-123456789012345678.00000001')).toBe('-123,456,789,012,345,678.00000001')
    for (const raw of ['', undefined, '1e6', '+1.3', 'NaN']) expect(decimalLabel(raw)).toBe('不可用')
  })
  it('rejects partial or foreign tariff snapshots', () => {
    expect(matchesTariffs(binding, day, { current, next })).toBe(true)
    for (const change of [
      { currency: 'USD' },
      { account: '8001001' },
      { contract: 'IC2701' },
      { version: '' },
      { fillPrice: '4002.6' },
      { riskMargin: '' },
      { openFee: '' },
      { day },
    ]) {
      expect(matchesTariffs(binding, day, { current, next: { ...next, ...change } })).toBe(false)
    }
    expect(matchesTariffs(binding, day, { current, next }, '2026-12-27')).toBe(false)
    expect(matchesTariffs(binding, day, undefined)).toBe(false)
    expect(matchesTariffs(binding, day, { current: { ...current, mark: '' }, next })).toBe(false)
    expect(matchesTariffs(binding, day, { current: { ...current, closeTodayFee: '' }, next })).toBe(true)
  })
  it('uses validated identifiers and an explicit initial price', () => {
    expect(bindingIssue(binding)).toBe('')
    expect(bindingIssue({ ...binding, account: '123' })).toContain('账户')
    expect(bindingIssue({ ...binding, contract: '?' })).toContain('合约')
    for (const fillPrice of ['', '0', '0.000', '3.000000001', '1e6', '-1'])
      expect(bindingIssue({ ...binding, fillPrice })).toContain('成交价')
  })
})
