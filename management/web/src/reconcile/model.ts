export const fields = {
  balance: '现金余额',
  equity: '权益',
  margin: '持仓保证金',
  frozenMargin: '冻结保证金',
  frozenFee: '冻结手续费',
  held: '申请占用',
  available: '可用资金',
  fee: '手续费',
}
export const classes = {
  matched: '一致',
  difference: '金额差异',
  missingExternal: '缺柜台记录',
  missingInternal: '缺内部记录',
  incomplete: '字段不全',
}
export const states = { open: '待处理', pending: '待复核', tracked: '差异跟踪中', verified: '已核平' }
export type Values = Partial<Record<keyof typeof fields, string>>
export interface Balance {
  currency: string
  fields: Values
  version: number
  updatedAt: string
  opening: string | null
  rate: string | null
  prior: string | null
  rateVersion: number | null
  priorVersion: number | null
  baseEquity: string
  baseBalance: string
  fx: string
  missing: string
}
export interface Book {
  account: string
  name: string
  group: string
  version: number
  day: string
  previous: string
  cutoff: string
  statements?: string[]
  split?: Record<string, Values>
  counter: string
  external: string
  unavailable: string
  items: Balance[]
  totalEquity: string
  totalFx: string
}
export interface Snapshot {
  book: Book
  source: 'csv' | 'manual' | 'split'
  issues: number
  items: {
    currency: string
    external: Values | null
    delta: Values | null
    class: keyof typeof classes
  }[]
}
export interface Status {
  id: string
  account: string
  day: string
  cutoff: string
  counter: string
  external: string
  issues: number
  creator: string
  createdAt: string
  state: keyof typeof states
  version: number
  actor: string
}
export interface Detail {
  status: Status
  snapshot: Snapshot
  events: { actor: string; at: string; state: keyof typeof states; reason: string; version: number }[]
}

export interface StatementRow {
  currency: string
  values: Values
}
export function statement(book: Book, rows: StatementRow[]) {
  const keys = Object.keys(fields) as (keyof typeof fields)[]
  const all = [
    ['day', 'cutoff', 'counter', 'external', 'currency', ...keys],
    ...rows.map((r) => [
      book.day,
      book.cutoff,
      book.counter,
      book.external,
      r.currency,
      ...keys.map((k) => r.values[k]?.trim() || ''),
    ]),
  ]
  return all
    .map((row) =>
      row.map((v) => (/[",\n\r]/.test(v) ? '"' + v.replaceAll('"', '""') + '"' : v)).join(','),
    )
    .join('\r\n')
}
export function discrepancy(value?: string) {
  return !!value && !/^-?0(\.0+)?$/.test(value)
}
