import Decimal from 'decimal.js'
export const sources = { simulation: '管理端样本', platform: '平台离线投影' }
export const scopes = { account: '单账户', group: '账户组', family: '主子账户' }
export const states = { pending: '待复核', approved: '管理复核通过', rejected: '已驳回' }
export const actions = {
  limit: '观察限额',
  warning: '风险预警',
  noOpen: '禁止开仓',
  noBuy: '禁止买入',
  noSell: '禁止卖出',
  closeOnly: '只平不开',
  freeze: '冻结建议',
  manual: '人工干预',
  liquidate: '强平建议',
  deskPause: '模拟交易 · 暂停新委托',
  deskCloseOnly: '模拟交易 · 只平不开',
  deskNoBuy: '模拟交易 · 禁止买入',
  deskNoSell: '模拟交易 · 禁止卖出',
  deskLoss: '模拟交易 · 每户亏损限额',
  deskResume: '模拟交易 · 解除指定限制',
}
export interface Metric {
  key: string
  label: string
  unit: string
  description: string
  value: string
  missing: string
  limit: string
  min: boolean
  version: number
  breach: boolean | null
}
export interface Scope {
  source: keyof typeof sources
  scope: keyof typeof scopes
  target: string
  day: string
  currency: string
}
export interface Snapshot extends Scope {
  marks: { at: string; pnl: string }[] | null
  members: {
    id: string
    name: string
    version: number
    cutoff: string
    asOf: string | null
    complete: boolean
    bookVersion: number
    bookTime: string | null
  }[]
  positions: { contract: string; side: string; lots: string }[]
  metrics: Metric[]
  complete: boolean
  tradeGap: string
  fundGap: string
  revision: string
}
export interface RiskAction {
  restore?: string
  kind: keyof typeof actions
  metric: string
  threshold: string
  version: number
  contract: string
  side: string
  lots: number
}
export interface RiskCase extends RiskAction {
  desk?: {
    account: string
    releasedBy: string
    outcome?: '' | 'admitted' | 'rejected' | 'observed'
    reason?: string
    result: '' | 'blocked' | 'checked' | 'restored'
    at: string | null
    trader: string
    request: string
    line: number
  }[]
  id: string
  observation: Snapshot
  proposer: string
  reason: string
  proposedAt: string
  state: keyof typeof states
  reviewer: string
  decisionReason: string
  reviewedAt: string | null
  publishStatus: 'frozen'
  receiptStatus: 'unavailable'
}
export interface Monitor {
  tradeDay: string
  snapshot: Snapshot
  items: RiskCase[]
  total: number
}
export const categories = {
  all: '全部指标',
  fund: '资金与损益',
  position: '持仓与集中度',
  order: '委托与频率',
}
const fund = [
  'risk',
  'equity',
  'available',
  'occupied',
  'loss',
  'pnl',
  'intraday',
  'drawdown',
  'dailyDrawdown',
]
const position = ['position', 'net', 'side', 'product', 'symbol', 'market']
export function category(key: string) {
  return fund.includes(key) ? 'fund' : position.includes(key) ? 'position' : 'order'
}
export function observed(m: Metric | undefined) {
  if (!m?.value) return '—'
  const value = new Decimal(m.value)
  const amount = m.unit.length === 3 && /^[A-Z]{3}$/.test(m.unit)
  const [whole, part] = amount ? m.value.split('.') : value.toFixed().split('.')
  return (
    whole.replace(/\B(?=(\d{3})+(?!\d))/g, ',') +
    (part ? '.' + part : '') +
    (m.unit === '%' ? '%' : ' ' + m.unit)
  )
}
export function summarize(s: Snapshot, r: RiskAction) {
  if (r.kind === 'deskLoss') return actions.deskLoss + ' ' + r.threshold + ' ' + s.currency
  if (r.kind === 'deskResume') return actions.deskResume + ' #' + r.restore
  if (r.kind === 'liquidate') return [r.contract, r.side, r.lots + ' 手'].join(' · ')
  if (r.kind !== 'limit') return actions[r.kind]
  const m = s.metrics.find((v) => v.key === r.metric)
  return (m?.label || r.metric) + (m?.min ? ' ≥ ' : ' ≤ ') + r.threshold + ' ' + (m?.unit || '')
}
export function scopeOf(s: Snapshot): Scope {
  return { source: s.source, day: s.day, scope: s.scope, target: s.target, currency: s.currency }
}
