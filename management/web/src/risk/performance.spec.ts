import { expect, test } from 'vitest'
import { totals } from './performance'

test('同一交易员跨户精确合计，柜台版本和同名跨市场品种分开', () => {
  const first = {
    account: 'A',
    trader: 'T',
    counter: 'C',
    counterVersion: '1',
    market: 'M',
    product: 'P',
    contract: 'P1',
    lines: 1,
    executed: 2,
    closed: 1,
    realized: '9007199254740993.01',
    fee: '0.01',
    net: '9007199254740993.00',
  }
  const rows = [
    first,
    {
      ...first,
      account: 'B',
      market: 'N',
      counterVersion: '2',
      realized: '-9007199254740993.00',
      net: '-9007199254740993.01',
    },
  ]
  expect(totals(rows, 'trader')).toMatchObject([
    { name: 'T', lines: 2, executed: 4, closed: 2, realized: '0.01', fee: '0.02', net: '-0.01' },
  ])
  for (const key of ['account', 'counter', 'product', 'contract'] as const)
    expect(totals(rows, key)).toHaveLength(2)
})
