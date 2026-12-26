export const domains = {
  management: '管理与告警',
  trading: '交易规则',
  risk: '风险控制',
  settlement: '结算设置',
  connections: '柜台与服务',
}
export type Domain = keyof typeof domains
export function domainOf(value: unknown): Domain {
  return typeof value === 'string' && Object.hasOwn(domains, value) ? (value as Domain) : 'management'
}
export type Config = Record<string, string>
export interface Field {
  key: string
  label: string
  initial: string
  options?: string[]
  unit: string
  min: number
  max: number
}
export const effects = {
  pending: '待复核',
  rejected: '已驳回',
  active: '管理端生效',
  offline: '已复核 · 未接通',
  archived: '已归档',
}
export interface Version {
  id: string
  domain: Domain
  version: number
  previous: number
  source: number
  action: 'publish' | 'rollback'
  config: Config
  before: Config
  proposer: string
  proposedAt: string
  reason: string
  state: 'pending' | 'approved' | 'rejected'
  reviewer: string
  reviewedAt: string | null
  decisionReason: string
  effect: keyof typeof effects
}
export interface Policy {
  domain: Domain
  version: number
  current: Config
  defaults: Config
  fields: Field[]
  items: Version[]
  total: number
  pending: boolean
}
export type Task =
  | { kind: 'publish' }
  | { kind: 'rollback'; source: number; config: Config }
  | { kind: 'detail'; item: Version }
export function invalid(field: Field, value: string) {
  if (field.options) return !field.options.includes(value)
  if (field.max)
    return !/^(0|[1-9]\d*)$/.test(value) || Number(value) < field.min || Number(value) > field.max
  return !/^[A-Z][A-Z0-9_-]{0,23}$/.test(value)
}
export function changes(fields: Field[], before: Config, after: Config) {
  return fields.filter((f) => before[f.key] !== after[f.key])
}
