import {
  completeStatement,
  matchesTariffs,
  type Binding,
  type Tariffs,
  type DailyStatement,
} from './ledger'
export const labels = {
  cutoff: '结算截止',
  roll: '日切',
  settle: '结算',
  publish: '结算数据上场',
  approve: '复核结算',
  resolve: '查证冻结',
}
export const points = ['cutoff', 'roll', 'settle', 'publish'] as const
export type Point = (typeof points)[number]
export type Action = keyof typeof labels
export const states = {
  waiting: '等待',
  queued: '已排队',
  running: '执行中',
  done: '已完成',
  frozen: '冻结',
}
export const versionStates = {
  pending: '待复核',
  active: '已批准',
  rejected: '已驳回',
  archived: '已归档',
}
export const scopes = { daily: '每日', special: '指定日' }
export const offsets = ['前一日', '当日', '次日']
export interface Timing {
  mode: 'manual' | 'timed' | 'immediate'
  clock: string
  offset: -1 | 0 | 1
}
export type Plan = Record<Point, Timing>
export interface Market {
  market: string
  zone: string
  day: string
  next: string
}
interface Schedule {
  binding?: Binding
  rates?: Tariffs
  market: string
  zone: string
  day: string
  id: string
  plan: Plan
  proposer: string
  reviewer: string
}
export interface Version extends Schedule {
  next: string
  base: string
  scope: keyof typeof scopes
  enabled: boolean
  state: keyof typeof versionStates
  reason: string
  decisionReason: string
}
export interface Run extends Schedule {
  next: string
  version: string
  due: Partial<Record<Point, string>>
  at: Partial<Record<Action, string>>
  steps: Record<Point, keyof typeof states>
  detail: string
  fills: string
  generation: string
  activeDay: string
  planReviewer: string
  settler: string
  evidence: string
  statement?: DailyStatement
  activeVersion?: string
  available?: string
  ownerAt?: string
}
export interface PostingQueue {
  count: number
  limit: number
  oldest: string
}

export function queueSummary(q: PostingQueue) {
  const free = q.limit - q.count
  return `待上场 ${q.count}/${q.limit} 批 · ${free > 0 ? '还可截止 ' + free + ' 批' : '截止容量已满'}`
}

export function queueHint(run: Run, busy: boolean | undefined) {
  const { settle, publish } = run.steps
  if (points.some((p) => run.steps[p] === 'frozen')) return '批次已冻结，请核查原回执，勿重发。'
  if (busy === undefined) return '请先核对结算版本。'
  if (busy) return '请先处理待决更正。'
  if ([settle, publish].some((s) => s === 'queued' || s === 'running')) return '正在处理，请等待回执。'
  if (settle !== 'done') return run.plan.settle.mode === 'manual' ? '等待人工结算。' : '等待计划结算。'
  if (!run.evidence || !completeStatement(run.statement)) return '请核查结算单和凭据。'
  if (!run.reviewer) return '等待独立复核结算单。'
  return run.plan.publish.mode === 'manual' ? '等待人工上场。' : '等待计划上场及回执。'
}

export interface Snapshot {
  backlog?: PostingQueue
  markets: Market[]
  market: string
  connected: boolean
  warning: string
  versions: Version[]
  runs: Run[]
}
export type Dialog =
  { kind: 'new' } | { kind: 'version'; item: Version } | { kind: 'run'; item: Run; action: Action }

export function display(timing: Timing) {
  if (timing.mode === 'manual') return '人工'
  if (timing.mode === 'immediate') return '复核后立即'
  return offsets[timing.offset + 1] + ' ' + timing.clock
}
export function draftOf(source?: Plan): Plan {
  return Object.fromEntries(
    points.map((key) => [key, source ? { ...source[key] } : { mode: 'manual', clock: '', offset: 0 }]),
  ) as Plan
}

export function validate(plan: Plan) {
  const minutes: Partial<Record<Point, number>> = {}
  for (const key of points) {
    const { mode, clock, offset } = plan[key]
    if (mode === 'manual' || (key === 'publish' && mode === 'immediate')) {
      if (clock || offset !== 0) return labels[key] + '非定时模式不能设置时间'
      continue
    }
    if (mode !== 'timed' || !/^([01]\d|2[0-3]):[0-5]\d$/.test(clock) || ![-1, 0, 1].includes(offset))
      return '请填写有效的' + labels[key] + '时间'
    const [hour, minute] = clock.split(':').map(Number)
    minutes[key] = 1440 * offset + hour * 60 + minute
  }
  for (const [before, after] of [
    ['cutoff', 'roll'],
    ['cutoff', 'settle'],
    ['cutoff', 'publish'],
    ['settle', 'publish'],
  ] as const) {
    if (
      minutes[before] !== undefined &&
      minutes[after] !== undefined &&
      minutes[after] < minutes[before]
    )
      return labels[after] + '时间不能早于' + labels[before]
  }
  return ''
}
export function sameScope(v: Version, scope: Version['scope'], day: string) {
  return v.scope === scope && (scope === 'daily' || v.day === day)
}

export function canReview(v: Version, username: string) {
  return v.state === 'pending' && !!username && !!v.proposer && username !== v.proposer
}

export interface Access {
  username: string
  execute: boolean
  review: boolean
  connected: boolean
  holdSettlement?: boolean
}

export function runStatus(run: Run) {
  if (points.some((key) => run.steps[key] === 'frozen')) return '有冻结'
  if (points.every((key) => run.steps[key] === 'done')) return '已完成'
  if (run.steps.settle === 'done' && !run.reviewer) return '待复核'
  return '未完成'
}

export function allowed(run: Run, action: Action, access: Access) {
  if (!access.connected || !access.username) return false
  const frozen = points.some((key) => run.steps[key] === 'frozen')
  if (action === 'resolve') return frozen && access.execute
  if (access.holdSettlement && ['settle', 'approve', 'publish'].includes(action)) return false
  if (!matchesTariffs(run.binding, run.day, run.rates, run.next)) return false
  const settled = completeStatement(run.statement) && run.steps.settle === 'done' && !!run.evidence
  if (action === 'approve') {
    return (
      settled &&
      !run.reviewer &&
      run.steps.publish === 'waiting' &&
      access.review &&
      !!run.proposer &&
      access.username !== run.proposer &&
      access.username !== run.settler
    )
  }
  if (!access.execute || run.plan[action].mode !== 'manual' || run.steps[action] !== 'waiting')
    return false
  if (action === 'cutoff') return true
  if (run.steps.cutoff !== 'done') return false
  return action !== 'publish' || (settled && !!run.reviewer && run.reviewer !== access.username)
}
