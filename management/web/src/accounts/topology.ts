import type { Values } from '../reconcile/model'
export interface Counter {
  code: string
  name: string
  vendor: string
  broker: string
  external: string
  login: string
  credential: string
  trade: string
  quote: string
  enabled: boolean
  version: number
}
export interface Internal {
  id: string
  name: string
  level: string
  parent: string
  group: string
  status: string
  version: number
  direct: boolean
  original: string
  routes: { market: string; counter: string; version: number }[]
}
export interface Topology {
  accounts: Internal[]
  counters: Counter[]
  markets: string[]
  run: string
  originals: string[]
}
export interface Statement {
  basis: object
  previous: string
  template: string
  current: boolean
  day: string
  totals: Record<string, Values> | null
  splits: Record<string, Record<string, Values>> | null
  details: Fact[] | null
  header: string
}
export interface Fact {
  account: string
  market: string
  contract: string
  kind: string
  reference: string
  side: string
  quantity: string
  price: string
}
export interface Family {
  count: number
  balances: {
    day: string
    currency: string
    books: number
    equity: string
    available: string
    margin: string
    fee: string
    pnl: string
  }[]
  positions: {
    market: string
    contract: string
    side: string
    quantity: string
    internal: string | null
  }[]
  missing: number
}
export type Edit =
  | { kind: 'counter'; counter?: Counter }
  | { kind: 'route'; master: Internal }
  | { kind: 'source'; original: string; account?: Internal }
  | { kind: 'book'; counter: Counter }
export function role(a: Internal) {
  return a.level === '独立账户' ? '待归类' : a.level
}
export function vendor(c: Counter) {
  return c.vendor === 'TAP' ? '易盛 TAP' : 'CTP'
}
