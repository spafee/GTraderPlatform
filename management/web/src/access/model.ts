export interface AccessRole {
  name: string
  permissions: string[]
  version: number
}
export interface AccessGroup {
  parameterMarkets?: string[]
  name: string
  role: string
  allAccounts: boolean
  groups: string[]
  accounts: string[]
  version: number
}
export interface AccessUser {
  department?: string
  departmentVersion?: number
  accountId?: string
  accountRun?: string
  mustChangePassword?: boolean
  locked?: boolean
  lockedUntil?: string | null
  failedAttempts?: number
  username: string
  group: string
  enabled: boolean
  builtin: boolean
  version: number
}
export interface AccessSession {
  username: string
  startedAt: string
  expiresAt: string
  current: boolean
}
export interface AccessSnapshot {
  parameterMarkets?: string[]
  currentRun?: string
  permissions: string[]
  roles: AccessRole[]
  groups: AccessGroup[]
  users: AccessUser[]
  sessions: AccessSession[]
}

export type Edit =
  | { kind: 'users'; user?: AccessUser; action?: 'toggle' }
  | { kind: 'users'; action: 'account-login'; user?: never }
  | { kind: 'users'; action: 'department' | 'reset-password' | 'lock' | 'unlock'; user: AccessUser }
  | { kind: 'groups'; group?: AccessGroup }
  | { kind: 'roles'; role?: AccessRole }
  | { kind: 'sessions'; username: string }

export const categories = { users: '用户', groups: '用户组', roles: '角色', sessions: '在线会话' }
export const grants: Record<string, string> = {
  'accounts.read': '查询账户',
  'accounts.write': '维护账户',
  'accounts.export': '导出账户',
  'trades.read': '查询交易',
  'risk.read': '查询风险处置',
  'risk.write': '申请风险处置',
  'risk.liquidate': '强平申请与复核',
  'platform.run': '启动平台离线演练',
  'mandates.read': '查询交易权限',
  'mandates.write': '申请交易权限',
  'rates.read': '查询保证金与手续费',
  'rates.write': '申请费率调整',
  'funds.read': '查询资金',
  'funds.write': '办理资金业务',
  'funds.submit': '分级资金经办（须初审和终审）',
  'funds.final': '资金终审',
  'funds.export': '导出资金流水',
  'reference.read': '查询基础资料',
  'reference.export': '导出基础资料',
  'reference.write': '维护基础资料',
  'settlement.read': '查询结算',
  'settlement.write': '办理结算与日切',
  'settlement.correct': '申请结算更正与追溯重算',
  'settlement.republish': '更正上场与原回执查证',
  'settlement.export': '导出结算单',
  review: '审批复核',
  'report.read': '查询报表',
  'report.export': '导出报表',
  'monitor.read': '查看监控',
  'system.write': '维护系统参数',
  'audit.read': '查看操作日志',
}

export function roleSummary(permissions: string[]) {
  return permissions.map((p) => grants[p] ?? p).join('、') || '无权限'
}

export function parameterSummary(group?: AccessGroup) {
  return group ? group.parameterMarkets?.join('、') || '全部市场' : '范围不可用'
}
export function scopeSummary(group?: AccessGroup) {
  if (!group) return '范围不可用'
  if (group.allAccounts) return '全部交易账户'
  return [...group.groups, ...group.accounts].join('、') || '未授权'
}

export function affectedUsers(edit: Edit, data: AccessSnapshot): Set<string> {
  if (edit.kind === 'sessions') return new Set([edit.username])
  if (edit.kind === 'users') return new Set(edit.user ? [edit.user.username] : [])
  const groups = new Set(
    edit.kind === 'roles'
      ? data.groups.filter((g) => g.role === edit.role?.name).map((g) => g.name)
      : edit.group
        ? [edit.group.name]
        : [],
  )
  return new Set(data.users.filter((u) => groups.has(u.group)).map((u) => u.username))
}

export function sessionSummary(sessions: AccessSession[]) {
  const grouped = new Map<string, AccessSession & { count: number }>()
  for (const session of sessions) {
    const existing = grouped.get(session.username)
    if (!existing) grouped.set(session.username, { ...session, count: 1 })
    else {
      existing.count++
      existing.current ||= session.current
      if (Date.parse(session.startedAt) > Date.parse(existing.startedAt))
        existing.startedAt = session.startedAt
      if (Date.parse(session.expiresAt) < Date.parse(existing.expiresAt))
        existing.expiresAt = session.expiresAt
    }
  }
  return Array.from(grouped.values()).sort(
    (a, b) => +b.current - +a.current || a.username.localeCompare(b.username),
  )
}

const requiredRead: Record<string, string> = {
  'accounts.write': 'accounts.read',
  'accounts.export': 'accounts.read',
  'trades.read': 'accounts.read',
  'risk.read': 'trades.read',
  'risk.write': 'risk.read',
  'risk.liquidate': 'risk.read',
  'platform.run': 'monitor.read',
  'mandates.read': 'accounts.read',
  'mandates.write': 'mandates.read',
  'rates.read': 'accounts.read',
  'rates.write': 'rates.read',
  'reference.write': 'reference.read',
  'reference.export': 'reference.read',
  'system.write': 'reference.read',
  'settlement.write': 'settlement.read',
  'settlement.correct': 'settlement.read',
  'settlement.republish': 'settlement.read',
  'settlement.export': 'settlement.read',
  'funds.read': 'accounts.read',
  'funds.write': 'funds.read',
  'funds.submit': 'funds.read',
  'funds.final': 'funds.read',
  'funds.export': 'funds.read',
  'report.export': 'report.read',
}
export function permissionError(permissions: string[], restricted: boolean) {
  if (!permissions.length) return '请至少勾选一项权限'
  if (permissions.includes('funds.submit') && permissions.includes('funds.write'))
    return '普通资金办理与分级经办只能选择一项'
  if (permissions.includes('funds.final') && !permissions.includes('review'))
    return '资金终审需同时勾选审批复核'
  if (permissions.includes('risk.read') && !permissions.includes('funds.read'))
    return '查询风险处置需要查询资金权限'
  if (restricted && permissions.includes('audit.read'))
    return '操作日志包含全局数据，用户组须拥有全部交易账户及市场参数范围。'
  for (const permission of permissions) {
    const need = requiredRead[permission]
    if (need && !permissions.includes(need))
      return '授予「' + grants[permission] + '」需同时勾选「' + grants[need] + '」'
  }
  return ''
}

export function sameItems(left: string[], right: string[]) {
  const set = new Set(left)
  return left.length === right.length && right.every((item) => set.has(item))
}
