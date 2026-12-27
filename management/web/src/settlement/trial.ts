import { format } from '../ledger/model'
import { timestamp } from '../format'
import type { LocationQuery } from 'vue-router'

export const scopes = {
  system: '全系统',
  market: '监管市场',
  exchange: '交易所',
  group: '账户组',
  account: '单账户',
}
export const kinds = { trial: '首次试算', recalc: '按最新资料重算', correction: '试算价更正' }
export const states = { pending: '待复核', approved: '已批准', rejected: '已驳回' }
export const statuses: Record<string, string> = {
  effective: '原样有效',
  corrected: '已更正',
  reversed: '已冲销',
  ok: '通过',
  blocked: '阻断',
}
export type Scope = keyof typeof scopes
export type Kind = keyof typeof kinds
export type State = keyof typeof states
export type Range = { day: string; scope: Scope; target: string }
export type Input = Range & { kind: Kind; baseId: string; contract: string; price: string }
type Choice = { code: string; name: string }
export interface Options {
  allAccounts: boolean
  markets: Choice[]
  exchanges: Choice[]
  groups: string[]
}
export const measures = {
  accounts: '账户',
  orders: '委托',
  fills: '原始成交',
  positions: '持仓条目',
  pending: '未决',
  abnormal: '异常委托',
  differences: '内外差异',
  issues: '核查事项',
  quantity: '有效手数',
  pnl: '试算盈亏',
  margin: '试算保证金',
  fee: '试算手续费',
}
export interface Summary {
  accounts: number
  orders: number
  fills: number
  positions: number
  pending: number
  abnormal: number
  differences: number
  issues: number
  quantity: string
  pnl: string
  margin: string
  fee: string
}
export type Batch = Input & {
  id: string
  state: State
  applicant: string
  reason: string
  submittedAt: string
  reviewer: string
  reviewNote: string
  reviewedAt: string
  summary: Summary
  frozen: true
}
export interface History {
  items: Batch[]
  page: number
  size: number
  total: number
}
export const tables = {
  checks: '检查进度',
  issues: '核查事项',
  positions: '持仓试算',
  fills: '成交与费用',
  books: '资金核对',
}
export type Table = keyof typeof tables
export const columns = {
  checks: { name: '检查项', status: '结果', detail: '检查说明' },
  issues: { account: '账户', contract: '合约', code: '问题代码', message: '差异与冻结原因' },
  positions: {
    account: '账户',
    contract: '合约',
    side: '方向',
    currency: '币种',
    quantity: '手数',
    avgPrice: '开仓均价',
    settlement: '试算结算价',
    priceSource: '价格依据',
    pnl: '试算盈亏',
    margin: '试算保证金',
    marginSource: '保证金依据',
    multiplier: '乘数',
    market: '交易所',
  },
  fills: {
    account: '账户',
    fillId: '成交编号',
    contract: '合约',
    side: '方向',
    status: '状态',
    rawQuantity: '原始手数',
    rawPrice: '原始价',
    quantity: '有效手数',
    price: '有效价',
    currency: '币种',
    fee: '试算手续费',
    feeSource: '费率依据',
    orderId: '委托编号',
    market: '交易所',
  },
  books: {
    account: '账户',
    currency: '币种',
    reconcile: '账面核对',
    balance: '余额',
    equity: '权益',
    available: '可用',
    held: '申请冻结',
    margin: '保证金',
    fee: '手续费',
    pnl: '盈亏',
    fxRate: '结算汇率',
    fxSource: '汇率依据',
    baseEquity: '折合权益 CNY',
    updatedAt: '账面更新（北京）',
  },
}
export const notes = {
  checks: '同步检查各步骤。阻断事项可登记试算并复核，正式结算保持冻结。',
  issues: '显示本次快照的核查事项。修正资料后请基于最新批准批次重新试算。',
  positions:
    '仅当日样本开仓。盈亏按开仓至试算结算价计算，保证金按合约方向汇总后估算，采用单腿、投机、普通日盘场景。',
  fills:
    '手续费按有效开仓成交和已审批费率估算，采用单腿、投机、普通日盘场景。冲销后有效手数为零，缺失价格不可用。',
  books:
    '仅列该日已建资金簿。此处是整户账面，市场或交易所范围也不分摊。按结算汇率折合 CNY，不与局部样本直接相减。',
}
export type Items = { [K in Table]: Record<keyof (typeof columns)[K], string>[] }
export type Statement = Range &
  Items & { source: 'simulation'; cutoff: string; asOf: string; frozen: true; summary: Summary }
export type Preview = { statement: Statement; token: string }
export type Detail = { batch: Batch; statement: Statement }
export type Dialog =
  | { mode: 'preview'; input: Input; preview: Preview; origin?: Detail }
  | { mode: 'saved'; batch: Batch; compareId?: string }

export const amountKeys = new Set([
  'quantity',
  'avgPrice',
  'settlement',
  'pnl',
  'margin',
  'multiplier',
  'rawQuantity',
  'rawPrice',
  'price',
  'fee',
  'balance',
  'equity',
  'available',
  'held',
  'fxRate',
  'baseEquity',
])
export function show(key: string, value: string | number | undefined | null) {
  if (value == null || value === '') return '不可用'
  const text = String(value)
  if (amountKeys.has(key)) return /^-?\d+(\.\d+)?$/.test(text) ? format(text) : '不可用'
  if (key === 'status') return statuses[text] ?? text
  if (key === 'updatedAt' || key === 'asOf') {
    const fraction = /T\d\d:\d\d:\d\d(\.\d+)/.exec(text)?.[1] ?? ''
    return timestamp(text) + (/^\.0+$/.test(fraction) ? '' : fraction)
  }
  return text
}
export function rangeName(input: Range) {
  return [scopes[input.scope], input.target].filter(Boolean).join(' · ')
}
export function sameRange(a: Range, b: Range) {
  return a.day === b.day && a.scope === b.scope && a.target === b.target
}
export function sameRequest(a: Input, b: Input) {
  return (
    sameRange(a, b) &&
    a.kind === b.kind &&
    a.baseId === b.baseId &&
    a.contract === b.contract &&
    a.price === b.price
  )
}
export function validSnapshot(s: Statement, range: Range) {
  return (
    s?.source === 'simulation' &&
    s.frozen === true &&
    sameRange(s, range) &&
    (Object.keys(tables) as Table[]).every((key) => Array.isArray(s[key])) &&
    (range.scope !== 'account' ||
      ([...s.books, ...s.positions, ...s.fills].every((row) => row.account === range.target) &&
        s.issues.every((row) => !row.account || row.account === range.target)))
  )
}
export function validDetail(detail: Detail, id: string, range: Range) {
  return (
    detail.batch.id === id &&
    sameRange(detail.batch, range) &&
    detail.batch.frozen === true &&
    validSnapshot(detail.statement, range)
  )
}
export function initial(query: LocationQuery, options: Options): Input {
  const day = query.day === undefined ? '2026-12-25' : typeof query.day === 'string' ? query.day : ''
  const account = typeof query.account === 'string' ? query.account : ''
  return {
    day,
    scope: query.account !== undefined || !options.allAccounts ? 'account' : 'system',
    target: account,
    kind: 'trial',
    baseId: '',
    contract: '',
    price: '',
  }
}
export function allowed(o: Options) {
  return (Object.keys(scopes) as Scope[]).filter(
    (key) => key === 'account' || o.allAccounts || (key === 'group' && o.groups.length > 0),
  )
}
export function choices(o: Options, scope: Scope | '') {
  if (scope === 'market') return o.markets
  if (scope === 'exchange') return o.exchanges
  if (scope === 'group') return o.groups.map((code) => ({ code, name: '' }))
  return []
}
export function validate(input: Input, o: Options, base?: Detail) {
  const { day, target, scope, kind, baseId, price, contract } = input
  if (
    !/^\d{4}-\d\d-\d\d$/.test(day) ||
    !Number.isFinite(Date.parse(day)) ||
    new Date(day).toISOString().slice(0, 10) !== day
  )
    return '请核对试算交易日'
  if (!allowed(o).includes(scope)) return '当前账户权限不覆盖此范围'
  if (
    scope === 'system'
      ? target !== ''
      : scope === 'account'
        ? !/^\d{6,18}$/.test(target)
        : !choices(o, scope).some((option) => option.code === target)
  )
    return '请选择有效的' + scopes[scope]
  if (kind === 'trial') return baseId || price || contract ? '首次试算不允许指定修订内容' : ''
  if (!base || !validDetail(base, baseId, input) || base.batch.state !== 'approved')
    return '只能基于同日、同范围已批准的批次修订'
  if (kind === 'recalc') return price || contract ? '重算须使用最新资料' : ''
  if (!base.statement.positions.some((row) => row.contract === contract)) return '请选择原批次持仓合约'
  if (!/^(0|[1-9]\d{0,9})(\.\d{1,8})?$/.test(price) || !/[1-9]/.test(price))
    return '试算价必须大于零，整数最多 10 位，小数最多 8 位'
  return ''
}
