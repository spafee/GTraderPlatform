import { describe, it, expect } from 'vitest'
import { domainOf, invalid, changes } from './model'
const field = { key: 'retainDays', label: '天数', initial: '30', unit: '天', min: 1, max: 3650 }
describe('版本参数', () => {
  it('preserves zero and rejects noncanonical values and freeform credentials', () => {
    expect(invalid({ ...field, min: 0 }, '0')).toBe(false)
    for (const value of ['', '1.0', '30e2', '01', '-1', '3651']) expect(invalid(field, value)).toBe(true)
    expect(invalid({ ...field, max: 0 }, 'http://channel')).toBe(true)
    expect(domainOf('constructor')).toBe('management')
  })
  it('compares only declared settings', () => {
    expect(changes([field], { retainDays: '30' }, { retainDays: '7' })).toEqual([field])
    expect(changes([field], { retainDays: '30' }, { retainDays: '30', other: '1' })).toHaveLength(0)
  })
})
