import Decimal from 'decimal.js'

// One book has at most 4096 request lines, each with signed 64-bit minor units.
const Money = Decimal.clone({ precision: 40 })
export type Performance = {
  account: string
  trader: string
  market: string
  product: string
  contract: string
  counter: string
  counterVersion: string
  lines: number
  executed: number
  closed: number
  realized: string
  fee: string
  net: string
}
export const by = {
  trader: '交易员',
  account: '交易账户',
  counter: '柜台账户',
  product: '品种',
  contract: '合约',
}
export type Axis = keyof typeof by

export function totals(rows: Performance[], axis: Axis) {
  const groups = new Map<string, Performance[]>()
  for (const row of rows) {
    const key =
      axis === 'counter'
        ? row.counter + ' · v' + row.counterVersion
        : axis === 'product' || axis === 'contract'
          ? (row.market || '未知市场') + ' · ' + (row[axis] || '未记录')
          : row[axis]
    const list = groups.get(key)
    if (list) list.push(row)
    else groups.set(key, [row])
  }
  return [...groups]
    .map(([name, items]) => {
      const sum = (field: 'fee' | 'realized' | 'net') =>
        items
          .reduce((v, r) => v.plus(r[field]), new Money(0))
          .toFixed(items[0][field].split('.')[1]?.length ?? 0)
      const count = (field: 'lines' | 'executed' | 'closed') => items.reduce((v, r) => v + r[field], 0)
      return {
        name,
        items,
        lines: count('lines'),
        executed: count('executed'),
        closed: count('closed'),
        realized: sum('realized'),
        fee: sum('fee'),
        net: sum('net'),
      }
    })
    .sort((a, b) => new Money(b.net).cmp(a.net) || a.name.localeCompare(b.name, 'zh-CN'))
}
