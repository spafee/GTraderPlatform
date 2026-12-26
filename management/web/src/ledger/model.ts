import Decimal from 'decimal.js'
export const kinds: Record<string, string> = {
  deposit: '入金',
  withdraw: '出金',
  transfer: '内部转账',
  allocation: '主子划拨',
  convert: '换汇',
  adjust: '人工调整',
  fee: '费用补扣',
  correction: '差错更正',
  reversal: '冲正',
}
export const events: Record<string, string> = { hold: '冻结', release: '释放', post: '过账' }
export const dimensions = {
  kind: '业务',
  account: '账户',
  day: '交易日',
  event: '事件',
  group: '账户组',
}
export type Dimension = keyof typeof dimensions
export interface LedgerQuery {
  account: string
  currency: string
  request: string
  kind: string
  event: string
  group: string
  from: string
  until: string
  by: Dimension
}
export function emptyQuery(): LedgerQuery {
  return {
    account: '',
    currency: '',
    request: '',
    kind: '',
    event: '',
    group: '',
    from: '',
    until: '',
    by: 'kind',
  }
}
export interface Total {
  currency: string
  key: string
  count: number
  income: string
  outflow: string
  net: string
  frozen: string
  fee: string
}
export interface Row {
  id: string
  request: string
  clientId: string
  original: string
  at: string
  day: string
  kind: string
  event: string
  account: string
  currency: string
  peer: string
  peerCurrency: string
  delta: string
  heldDelta: string
  feeDelta: string
  balanceBefore: string
  balanceAfter: string
  equityBefore: string
  equityAfter: string
  heldBefore: string
  heldAfter: string
  availableBefore: string
  availableAfter: string
  actor: string
  applicant: string
  reason: string
}
export interface Sheet {
  revision: string
  next: string
  total: number
  items: Row[]
  totals: Total[]
  breakdown: Total[]
  moreGroups: boolean
}
export function format(text: string, signed = false) {
  if (!/^-?\d+(\.\d+)?$/.test(text)) return '—'
  const [whole, fraction] = text.split('.')
  return (
    (signed && new Decimal(text).gt(0) ? '+' : '') +
    whole!.replace(/\B(?=(\d{3})+(?!\d))/g, ',') +
    (fraction ? '.' + fraction : '')
  )
}
export function descend(q: LedgerQuery, t: Total) {
  const next = { ...q, currency: t.currency }
  if (q.by === 'day') {
    next.from = t.key
    next.until = t.key
  } else next[q.by] = t.key
  return next
}
export function columns(items: Total[], by: Dimension) {
  const largest = new Map<string, Decimal>()
  for (const t of items)
    largest.set(t.currency, Decimal.max(largest.get(t.currency) ?? 0, t.outflow, t.income))
  return items.map((t) => {
    const top = largest.get(t.currency)!
    function width(value: string) {
      return top.isZero() ? '0%' : new Decimal(value).mul(100).div(top).toFixed(3) + '%'
    }
    return {
      ...t,
      label: by === 'kind' ? kinds[t.key] : by === 'event' ? events[t.key] : t.key,
      left: width(t.outflow),
      right: width(t.income),
    }
  })
}
