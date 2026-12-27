import { describe, it, expect } from 'vitest'
import { money, percent, riskHigh, riskPercent } from './format'
describe('financial display', () => {
  it('keeps cents, explicit signs and missing data separate', () => {
    expect(money('90071992547409931.08')).toBe('90,071,992,547,409,931.08')
    expect(money('-7012.2', true)).toBe('-7,012.20')
    expect(money('1.03', true)).toBe('+1.03')
    expect(money(null)).toBe('—')
    expect(money('0.00', true)).toBe('0.00')
  })
  it('uses server percentage units without an additional conversion', () => {
    expect(percent('0.003000')).toBe('0.003%')
    expect(riskPercent('28.00')).toBe('28.00%')
    expect(riskPercent(null)).toBe('—')
    expect(percent(null)).toBe('—')
    expect(riskHigh('65.00')).toBe(true)
    expect(riskHigh('64.99')).toBe(false)
  })
})
