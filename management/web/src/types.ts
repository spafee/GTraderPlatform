export const groups = ['自营交易', '量化策略', '资产管理', '套利对冲'] as const
export const statuses = ['正常', '只平仓', '已冻结'] as const
export interface User {
  username: string
  role: 'admin' | 'viewer' | 'operator'
  permissions: string[]
  allAccounts: boolean
  groups: string[]
  accounts: string[]
}
export interface Summary {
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
  group: (typeof groups)[number]
  status: (typeof statuses)[number]
  marginRate: string
  openRate: string
  closeRate: string
  todayRate: string
}
export interface Account extends AccountFields, Summary {
  version: number
}
export interface Portfolio {
  items: Account[]
  revision: string
  total: number
  alertCount: number
  summary: Summary
  groups: GroupSummary[]
  trend: TrendPoint[]
  tradingDay: string
  asOf: string
}
export type Sort = keyof Summary | 'name' | 'id' | 'status' | 'group'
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
