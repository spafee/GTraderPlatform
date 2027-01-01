export const groups = ['自营交易', '量化策略', '资产管理', '套利对冲'] as const
export const openingStatuses = ['正常', '只读', '只平仓', '禁止交易', '已冻结'] as const
export const statuses = [...openingStatuses, '已停用', '已销户'] as const
export const levels = ['独立账户', '主账户', '子账户'] as const
export const accountPurposes = ['交易账户', '资金账户', '未设置'] as const
export const accountTypes = ['自营', '资管', '模拟', '测试'] as const
export function statusLabel(value: string) {
  return value === '只平仓' ? '禁止开仓 / 只平仓' : value
}
export interface User {
  parameterMarkets?: string[]
  dataProfile?: string
  runAccount?: boolean
  businessDay?: string
  mustChangePassword?: boolean
  uatOrders?: boolean
  autoSettlement?: boolean
  archiveHosts?: string[]
  username: string
  role: 'admin' | 'viewer' | 'operator'
  permissions: string[]
  allAccounts: boolean
  groups: string[]
  accounts: string[]
}
export interface FundingHolds {
  held: string
  frozenMargin: string
  frozenFee: string
}
export interface Summary extends Partial<FundingHolds> {
  equity: string
  margin: string
  available: string
  pnl: string
  fee: string
  risk: string | null
}
export interface TrendPoint {
  date: string
  equity: string
  pnl: string
  margin: string
  available: string
}
export interface GroupSummary {
  group: string
  equity: string
  count: number
}
export interface AccountFields {
  id: string
  name: string
  group: string
  level: (typeof levels)[number]
  purpose: (typeof accountPurposes)[number]
  type: (typeof accountTypes)[number]
  parent: string
  status: (typeof statuses)[number]
  marginRate: string
  openRate: string
  closeRate: string
  todayRate: string
}
export interface Account extends AccountFields, Omit<Summary, keyof FundingHolds>, FundingHolds {
  template: string
  templateVersion: number
  parentHidden?: boolean
  version: number
}
export interface RunBalance extends Summary {
  id: string
  name: string
  group: string
  day: string
  internal?: string
  term: string
  cut: string
  opening: string
  working: string
  filled: string
  marginPerLot: string
  feePerLot: string
}
export type PortfolioRow = Account | RunBalance
export interface Portfolio<Row extends PortfolioRow = Account> {
  items: Row[]
  run?: string
  mixedCuts?: boolean
  revision: string
  total: number
  alertCount: number
  summary: Summary
  groups: GroupSummary[]
  trend: TrendPoint[]
  tradingDay: string
  asOf: string
  updatedAt?: string | null
}
export type Sort = Exclude<keyof Summary, keyof FundingHolds> | 'name' | 'id' | 'status' | 'group'
export type PortfolioView = 'home' | 'accounts' | 'stats' | 'risk'
export interface AuditEvent {
  id: number
  at: string
  username: string
  action: string
  target: string
  reason: string
  before: Record<string, unknown> | null
  after: Record<string, unknown> | null
}
