import type { PostingQueue } from './schedule'
import { matchesTariffs, type Binding, type Tariffs } from './ledger'
import { difference } from '../settlement/trialDiff'
import { validMark, type RevisionInput } from './revision'

export const portfolioEndpoint = '/api/market-schedule/portfolio'
export const pageSize = 20
export const streamStates = {
  registered: '已登记',
  pending: '计划待复核',
  active: '计划已启用',
  prepared: '待上场',
  published: '已上场',
  frozen: '已冻结',
  verifying: '上场查证中',
}
export interface Allocation {
  market: string
  account: string
  contract: string
  allocation: string
}
interface Cash {
  account: string
  currency: string
  allocation: string
  balance: string
  margin: string
  available: string
}
export interface Ledger extends Allocation, Cash {
  backlog?: PostingQueue
  stream: string
  product: string
  day: string
  version: string
  position: string
  state: keyof typeof streamStates
}
export interface Portfolio {
  items: Ledger[]
  total: number
  totals: (Cash & { complete: boolean })[]
}
const code = /^[A-Z][A-Z0-9._-]{0,23}$/
const accountID = /^\d{6,18}$/
export function streamID(value: unknown): value is string {
  return typeof value === 'string' && /^PF-[1-9]\d{0,18}$/.test(value)
}
export function validLedger(item: Ledger) {
  return (
    !!item &&
    streamID(item.stream) &&
    typeof item.account === 'string' &&
    accountID.test(item.account) &&
    [item.market, item.product, item.contract].every(
      (field) => typeof field === 'string' && code.test(field),
    ) &&
    /^[A-Z]{3}$/.test(item.currency) &&
    validMark(item.allocation) &&
    Object.hasOwn(streamStates, item.state)
  )
}

export function parseAllocations(input: string) {
  const seen = new Set<string>()
  const items: Allocation[] = []
  const fail = (issue: string) => ({ issue, items: [] as Allocation[] })
  for (const [index, line] of input.split(/\r?\n/).entries()) {
    if (!line.trim()) continue
    const parts = line.trim().split(/\s*[,，\t]\s*| +/)
    const [market, account, contract, allocation] = parts
    const prefix = '第 ' + (index + 1) + ' 行'
    if (parts.length !== 4) return fail(prefix + '需要填写市场、账户、合约、分配本金四列')
    if (!code.test(market.toUpperCase()) || !code.test(contract.toUpperCase()))
      return fail(prefix + '市场或合约代码无效')
    if (!accountID.test(account) || !/[1-9]/.test(account))
      return fail(prefix + '账户编号需要 6 至 18 位数字')
    if (!validMark(allocation)) return fail(prefix + '本金应大于 0，最多 10 位整数和 8 位小数')
    const item = { market: market.toUpperCase(), account, contract: contract.toUpperCase(), allocation }
    const key = [item.market, account, item.contract].join('/')
    if (seen.has(key)) return fail(prefix + '与前面账簿重复 · ' + key)
    seen.add(key)
    items.push(item)
    if (items.length > 200) return fail('每次最多登记 200 个账簿')
  }
  return items.length ? { items, issue: '' } : fail('请粘贴至少一行账簿')
}

export function canSelect(item: Ledger, first?: Ledger) {
  return (
    validLedger(item) &&
    item.state === 'published' &&
    /^\d{4}-\d\d-\d\d$/.test(item.day) &&
    /^[1-9]\d*$/.test(item.version) &&
    (!first ||
      (first.day === item.day && first.market === item.market && first.contract === item.contract))
  )
}

export function priceRevisions(rows: Ledger[], mark: string, reason: string): RevisionInput[] {
  if (
    !reason.trim() ||
    !validMark(mark) ||
    !rows.length ||
    rows.length > pageSize ||
    new Set(rows.map((row) => row.stream)).size !== rows.length ||
    !rows.every((row) => canSelect(row, rows[0]))
  )
    return []
  return rows.map(({ stream, day }) => ({
    market: stream,
    day,
    scope: 'market',
    target: stream,
    mark,
    rates: false,
    adjustment: '0',
    reason: reason.trim(),
  }))
}

export function canPlan(item: Ledger, first?: Ledger) {
  return (
    validLedger(item) &&
    item.state === 'registered' &&
    !item.version &&
    !item.day &&
    (!first ||
      (first.state === 'registered' && first.market === item.market && first.contract === item.contract))
  )
}
export function planBinding(row: Ledger, fillPrice: string): Binding {
  return { account: row.account, contract: row.contract, fillPrice }
}
export function confirmedRates(row: Ledger, day: string, fillPrice: string, quotes?: Tariffs) {
  return (
    matchesTariffs(planBinding(row, fillPrice), day, quotes) &&
    quotes.current.currency === row.currency &&
    difference(row.allocation, quotes.current.opening!) === '0' &&
    difference(fillPrice, quotes.current.fillPrice) === '0'
  )
}
