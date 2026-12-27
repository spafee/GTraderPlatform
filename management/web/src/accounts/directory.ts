import type { Account, AccountFields } from '../types'
import { openingStatuses, statusLabel } from '../types'

export const groupKinds = ['机构', '部门', '交易团队', '自定义'] as const
export interface AccountGroup {
  name: string
  kind: (typeof groupKinds)[number]
  parent: string
  version: number
}

export type Template = Omit<AccountFields, 'id' | 'group' | 'parent'> & { version: number }
export interface Directory {
  groups: AccountGroup[]
  templates: Template[]
  canManage: boolean
}
export interface Bindings {
  traders: string[]
  funds: string[]
  counters: { counter: string; external: string }[]
}
export interface Terminal {
  id: string
  name: string
  enabled: boolean
  online: boolean
  lastLogin: string
}
export interface Profile {
  account: Account
  bindings: Bindings
  bindingsLocked: boolean
  terminals: Terminal[]
  events: { at: string; terminal: string; action: string }[]
}

export type DirectoryAction =
  | { kind: 'group'; group?: AccountGroup }
  | { kind: 'template'; template?: Template }
  | { kind: 'batch'; template?: Template }
  | { kind: 'bindings'; profile: Profile }
  | { kind: 'copy'; account: Account }
  | { kind: 'terminal'; account: Account; terminal: Terminal; action: 'revoke' | 'enable' | 'disable' }

export const rates = {
  marginRate: '保证金率',
  openRate: '开仓手续费',
  closeRate: '平昨手续费',
  todayRate: '平今手续费',
}
export const defaultDraft = {
  marginRate: '14',
  openRate: '0.003',
  closeRate: '0.003',
  todayRate: '0.03',
}
export const draftNote = 'IF 股指期货旧模拟草稿，仅供留档，不参与费率试算或交易。'
export const terminalActions = { revoke: '强制下线', enable: '启用终端', disable: '禁用终端' }
export const rateKeys = Object.keys(rates) as (keyof typeof rates)[]

export function statusChoices(account: Account | null) {
  if (!account) return [...openingStatuses]
  if (account.status === '已销户') return ['已销户']
  if (account.status === '已停用')
    return account.parentHidden ? ['已停用', '已冻结'] : ['已停用', '已冻结', '已销户']
  return [...openingStatuses, '已停用']
}

export function displayAccountField(key: keyof AccountFields, field: string) {
  if (key === 'status') return statusLabel(field)
  if (key in rates) return field + '%'
  return field || '无'
}
export function normalizeGroups(directory?: Directory) {
  const labels = directory?.groups.map((g) => g.name) ?? []
  const index = labels.indexOf('自营交易')
  if (index > 0) labels.unshift(...labels.splice(index, 1))
  return labels
}

export function batchRows(text: string, group: string, parent: string) {
  const lines = text.trim().split(/\r?\n/)
  if (!text.trim() || lines.length > 100) throw new Error('请填写 1–100 个账户，每行一户')
  const seen = new Set<string>()
  return lines.map((line, i) => {
    const match = /^(\d{6,18})[ \t]+([^\t]+)$/.exec(line.trim())
    if (!match || !match[2].trim() || Array.from(match[2].trim()).length > 40)
      throw new Error('第 ' + (i + 1) + ' 行应为 6–18 位账户编号和 1–40 字名称，用空格或制表符分隔')
    const id = match[1]
    if (seen.has(id)) throw new Error('账户编号重复 · ' + id)
    seen.add(id)
    return { id, name: match[2].trim(), group, parent }
  })
}

export function bindingDraft(traderText: string, funds: string[], counterText: string): Bindings {
  const traders = traderText.trim() ? traderText.trim().split(/[\s,，]+/) : []
  if (traders.some((t) => !/^[A-Za-z0-9][A-Za-z0-9_.-]{0,31}$/.test(t)))
    throw new Error('交易员编号限 32 位，以字母或数字开头，可含点、下划线和短横线')
  const counters = counterText.trim()
    ? counterText
        .trim()
        .split(/\r?\n/)
        .map((line, i) => {
          const match =
            /^([A-Za-z0-9][A-Za-z0-9_.-]{0,31})[ \t]+([A-Za-z0-9][A-Za-z0-9_.-]{0,47})$/.exec(
              line.trim(),
            )
          if (!match)
            throw new Error(
              '第 ' + (i + 1) + ' 行请输入柜台代码和外部账户号，用空格分隔，分别不超过 32、48 位',
            )
          return { counter: match[1], external: match[2] }
        })
    : []
  for (const list of [traders, funds, counters.map((c) => c.counter + ' ' + c.external)]) {
    if (list.length > 50) throw new Error('每类绑定最多 50 条')
    if (list.length !== new Set(list).size) throw new Error('请移除重复绑定')
  }
  return { traders, funds, counters }
}
