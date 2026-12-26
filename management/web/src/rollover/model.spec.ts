import { describe, it, expect } from 'vitest'
import { cents, followingDay, inNewYork } from './model'

describe('independent trading day', () => {
  it('keeps USD integer cents and ticks exact', () => {
    expect(cents('99999898')).toBe('999,998.98')
    expect(cents('99')).toBe('0.99')
    expect(cents('9007199254740993')).toBe('90,071,992,547,409.93')
    expect(cents('')).toBe('不可用')
  })
  it('computes calendar dates without a browser timezone and labels New York DST', () => {
    expect(followingDay('2028-02-28')).toBe('2028-02-29')
    expect(inNewYork('2027-03-14T06:59:00Z')).toBe('2027-03-14 01:59:00')
    expect(inNewYork('2027-03-14T07:00:00Z')).toBe('2027-03-14 03:00:00')
  })
})
