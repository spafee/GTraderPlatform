import type { FundingHolds } from '../types'

export const actions = {
  deposit: '入金',
  withdraw: '出金',
  transfer: '内部转账',
  allocation: '主子划拨',
  convert: '换汇',
  adjust: '人工调整',
  fee: '费用补扣',
  correction: '差错更正',
}
export const kinds = { ...actions, reversal: '冲正' }
export type Kind = keyof typeof kinds
export const states = { pending: '待复核', approved: '已批准', rejected: '已驳回' }
export type State = keyof typeof states
export interface Page<T> {
  items: T[]
  total: number
  page: number
  size: number
}
export interface Currency {
  code: string
  name: string
  digits: number
  rounding: string
}
export interface Balance extends FundingHolds {
  account: string
  currency: string
  openingBalance: string | null
  prevEquity: string | null
  balance: string
  equity: string
  margin: string
  allocated?: string
  spendable?: string
  available: string
  fee: string
  realized: string | null
  unrealized: string | null
  pnl: string
  version: number
  updatedAt: string
}
export interface Balances extends Page<Balance> {
  day: string
  accountVersion: number
  status: string
  deposit: boolean
  withdraw: boolean
}
export function fundStage(item: FundRequest) {
  return item.twoStage ? (item.firstReviewer ? 'final' : 'first') : undefined
}
export function fundState(item: FundRequest) {
  if (item.state !== 'pending' || !item.twoStage) return states[item.state]
  return item.firstReviewer ? '待终审' : '待初审'
}
export function mayReview(
  item: FundRequest,
  user: string | undefined,
  can: (permission: string) => boolean,
) {
  return (
    item.state === 'pending' &&
    !!user &&
    user !== item.applicant &&
    user !== item.firstReviewer &&
    can('review') &&
    (fundStage(item) !== 'final' || can('funds.final'))
  )
}
export interface FundRequest {
  twoStage?: boolean
  firstReviewer?: string
  firstNote?: string
  firstAt?: string
  id: string
  clientId: string
  day: string
  kind: Kind
  account: string
  currency: string
  amount: string
  peer: string
  peerCurrency: string
  peerAmount: string
  originalId: string
  state: State
  reason: string
  applicant: string
  submittedAt: string
  reviewer: string
  reviewNote: string
  reviewedAt: string
  fxRate: string
  fxVersion: number
  canReverse: boolean
}
export interface Preview {
  request: FundRequest
  token: string
  hold: string
}
export interface Application {
  clientId: string
  kind: Kind
  reason: string
  account?: string
  currency?: string
  amount?: string
  peer?: string
  peerCurrency?: string
  originalId?: string
}
export function newClientID() {
  if (typeof crypto.randomUUID === 'function') return crypto.randomUUID()
  const bytes = crypto.getRandomValues(new Uint8Array(16))
  return 'fund-' + Array.from(bytes, (n) => n.toString(16).padStart(2, '0')).join('')
}

// Preserve all available decimal places. The CNY-only money formatter rounds to two.
export function amount(value?: string | null, signed = false) {
  if (typeof value !== 'string' || !/^[-]?\d+(?:\.\d+)?$/.test(value)) return '不可用'
  const [whole, fraction] = value.split('.')
  const sign = signed && !value.startsWith('-') && /[1-9]/.test(value) ? '+' : ''
  return sign + whole.replace(/\B(?=(\d{3})+(?!\d))/g, ',') + (fraction ? '.' + fraction : '')
}
export function signed(kind: string) {
  return kind === 'adjust' || kind === 'correction'
}
export function transfer(kind: string) {
  return kind === 'transfer' || kind === 'allocation'
}
export function blocked(status: string) {
  return !['正常', '只平仓', '禁止交易'].includes(status)
}
export function validateApplication(input: Application, rule: Currency | undefined, info?: Balances) {
  if (!input.reason.trim()) return '请填写申请原因'
  if (input.kind === 'reversal') return input.originalId ? '' : '缺少原申请编号'
  if (!input.account || !info || blocked(info.status)) return '当前账户不可办理资金业务'
  if (input.kind === 'deposit' && !info.deposit) return '当前账户无入金权限'
  if (input.kind === 'withdraw' && !info.withdraw) return '当前账户无出金权限'
  if (
    !rule ||
    rule.code !== input.currency ||
    !Number.isInteger(rule.digits) ||
    rule.digits < 0 ||
    rule.digits > 8
  )
    return '币种精度规则不可用'
  const value = input.amount ?? ''
  if (!/^-?(0|[1-9]\d{0,14})(\.\d{1,8})?$/.test(value) || !/[1-9]/.test(value))
    return '请输入非零金额，整数最多 15 位，小数最多 8 位'
  if (!signed(input.kind) && value.startsWith('-')) return '此项业务金额必须大于零'
  if ((value.split('.')[1]?.length ?? 0) > rule.digits)
    return rule.code + ' 金额最多允许 ' + rule.digits + ' 位小数'
  if (transfer(input.kind) && (!input.peer || input.peer === input.account))
    return '请选择不同的收款账户'
  if (input.kind === 'convert' && (!input.peerCurrency || input.peerCurrency === input.currency))
    return '请选择不同的目标币种'
  return ''
}
