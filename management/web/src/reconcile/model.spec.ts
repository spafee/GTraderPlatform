import { expect, it } from 'vitest'
import { discrepancy, statement, type Book } from './model'
it('preserves the exact cutoff, zero, blanks and encoded CSV values', () => {
  const book = {
    day: '2026-12-25',
    cutoff: '2026-12-26T08:15:01.127168+08:00',
    counter: 'LAB',
    external: '00081234',
  } as Book
  const rows = statement(book, [
    { currency: 'USD', values: { balance: '1000010001.12', equity: '0', held: '0.00', fee: '1,234' } },
  ]).split('\r\n')
  expect(rows[0]).toBe(
    'day,cutoff,counter,external,currency,balance,equity,margin,frozenMargin,frozenFee,held,available,fee',
  )
  expect(rows[1]).toBe(
    '2026-12-25,2026-12-26T08:15:01.127168+08:00,LAB,00081234,USD,1000010001.12,0,,,,0.00,,"1,234"',
  )
})
it('never rounds away a small denomination discrepancy', () => {
  expect(discrepancy('0.00000001')).toBe(true)
  expect(discrepancy('-0.001')).toBe(true)
  expect(discrepancy('0.00')).toBe(false)
  expect(discrepancy(undefined)).toBe(false)
})
