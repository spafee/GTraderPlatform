import { money } from '../format'

export const dayTypes = { workday: '工作日', holiday: '休市日', special: '特殊交易日' }
export type CalendarDay = { day: string; kind: keyof typeof dayTypes; version: number }

export interface Book {
  receipt: string
  account: string
  equity: string
  available: string
  margin: string
  currency: string
  contract: string
  lots: string
  priceTicks: string
  revision: number
}

export interface Basis {
  market: string
  zone: string
  day: string
  previous: string
  next: string
  account: string
  accountDay: string
  settlementDay: string
  calendar: CalendarDay[]
  active: number
  revision: number
  effective: string
  opening: Book | null
  closing:
    | (Book & { fee: string; opening: string; generation: string; cutoff: string; confirmedAt: string })
    | null
  platform: string
  verified: boolean
  continuity: string
}

export const states = {
  pending: '待复核',
  scheduled: '待执行',
  done: '已切换',
  rejected: '已驳回',
  frozen: '执行冻结',
}
export interface Plan {
  id: string
  basis: Basis
  scheduledAt: string | null
  proposer: string
  proposedAt: string
  reason: string
  reviewer: string
  reviewedAt: string | null
  decisionReason: string
  state: keyof typeof states
  executor: string
  executedAt: string | null
  outcome: string
}
export interface Overview {
  basis: Basis
  naturalDay: string
  businessDay: string
  local: string
  utc: string
  blocked: string
  key: string
  samples: string[]
  items?: Plan[]
  total?: number
  active?: boolean
}

export const platformState: Record<string, string> = {
  prepared: '准备完成',
  confirmed: '平台已确认',
  unknown: '回执未知',
  conflict: '凭据冲突',
  rejected: '平台拒绝',
}
export type Dialog =
  { mode: 'plan' } | { mode: 'calendar'; entry: CalendarDay } | { mode: 'detail'; item: Plan }

export function cents(value: string) {
  if (!/^\d+$/.test(value)) return '不可用'
  const raw = value.padStart(3, '0')
  return money(raw.slice(0, -2) + '.' + raw.slice(-2))
}
export function followingDay(day: string) {
  const date = new Date(day + 'T00:00:00Z')
  date.setUTCDate(date.getUTCDate() + 1)
  return date.toISOString().slice(0, 10)
}
export function inNewYork(value: string) {
  return new Intl.DateTimeFormat('sv-SE', {
    timeZone: 'America/New_York',
    year: 'numeric',
    month: '2-digit',
    day: '2-digit',
    hour: '2-digit',
    minute: '2-digit',
    second: '2-digit',
  }).format(new Date(value))
}
export function rollChecks(s: Overview) {
  const b = s.basis,
    sim = b.market === 'SIMX'
  const verified = sim && b.verified && !!b.closing
  const matched = !!b.revision && b.revision === b.active && b.revision === b.closing?.revision
  return [
    { name: '交易日历', ok: !!b.next, detail: b.next ? b.day + ' → ' + b.next : '缺少连续日历或开放日' },
    {
      name: '结算回执',
      ok: verified,
      detail: verified
        ? '回执 ' + b.closing!.receipt
        : (platformState[b.platform] || '暂无回执') + ' · 结算未核验',
    },
    {
      name: '交易与未决',
      ok: verified,
      detail: verified ? '截止 ' + b.closing!.cutoff + ' · 已逐笔核对，无未决' : '无完整核账证明',
    },
    {
      name: '开账参数',
      ok: matched,
      detail: b.revision
        ? '版本 ' + b.revision + ' · ' + b.effective + ' 起' + (matched ? '' : '，待核验')
        : '无已确认版本',
    },
    {
      name: '资金与持仓',
      ok: sim && !b.continuity && verified,
      detail: b.continuity || (verified ? '可生成独立开账快照' : '缺少承接依据'),
    },
  ]
}
