import { expect, it } from 'vitest'
import { format, columns, descend, emptyQuery, type Total } from './model'
it('流水保留币种原始位数与账户编号，未知数字不填零', () => {
  expect(format('123456789012345.10000001', true)).toBe('+123,456,789,012,345.10000001')
  expect(format('4230')).toBe('4,230')
  expect(format('')).toBe('—')
})
it('同一币种取柱宽，发生日可精确下钻', () => {
  const t: Total = {
    key: '2026-12-25',
    count: 1,
    currency: 'USD',
    net: '-1.00',
    income: '1.00',
    outflow: '2.00',
    fee: '0',
    frozen: '0',
  }
  const chart = columns(
    [t, { ...t, currency: 'JPY', outflow: '500' }, { ...t, income: '0', outflow: '0', currency: 'CNY' }],
    'day',
  )
  expect(chart[0]?.right).toBe('50.000%')
  expect(chart[2]?.left).toBe('0%')
  expect(descend({ ...emptyQuery(), by: 'day', account: '000001' }, t)).toMatchObject({
    account: '000001',
    currency: 'USD',
    from: t.key,
    until: t.key,
  })
})
