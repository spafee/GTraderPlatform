import { expect, it } from 'vitest'
import { category, observed, type Metric } from './model'

it('keeps absent values separate from a measured zero or a long currency amount', () => {
  expect(observed({ value: '', unit: '手' } as Metric)).toBe('—')
  expect(observed({ value: '0.00', unit: 'CNY' } as Metric)).toBe('0.00 CNY')
  expect(observed({ value: '9999999999999999.00000001', unit: 'USD' } as Metric)).toBe(
    '9,999,999,999,999,999.00000001 USD',
  )
  expect(observed({ value: '66.66666667', unit: '%' } as Metric)).toBe('66.66666667%')
})
it('groups marks, concentration and frequencies in their respective tabs', () => {
  expect(category('drawdown')).toBe('fund')
  expect(category('market')).toBe('position')
  expect(category('ratio')).toBe('order')
})
