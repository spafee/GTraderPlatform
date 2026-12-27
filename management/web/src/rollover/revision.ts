import { completeStatement, decimalLabel, statementGroups, type DailyStatement } from './ledger'
import { difference } from '../settlement/trialDiff'
import type { Run } from './schedule'

export const revisionEndpoint = '/api/market-schedule/revisions'
export const revisionStates = {
  computing: '后台重算中',
  preview: '待提交',
  pending: '待独立复核',
  approved: '待主管上场',
  queued: '已排队',
  running: '上场处理中',
  applied: '已确认上场',
  failed: '处理失败',
  rejected: '已驳回',
  cancelled: '已撤回',
  frozen: '已冻结，待查证',
  stale: '依据已变化，需重算',
}
export const revisionScopes = { account: '单账户', group: '账户组', market: '当前账簿' }
export const revisionActions = {
  submit: '提交独立复核',
  approve: '通过更正',
  reject: '驳回更正',
  cancel: '撤回更正',
  publish: '安排上场',
  resolve: '查证原回执',
}
export type Action = keyof typeof revisionActions
export type Scope = keyof typeof revisionScopes
export interface Current {
  adjustment?: string
  day: string
  version: string
  revision: string
  account: string
  contract: string
  currency: string
  group: string
  mark: string
  rateVersion: string
  statement: DailyStatement
  published: boolean
}
export interface RevisionRow {
  day: string
  before: Current
  after: Current
  delta: DailyStatement
}
export interface RevisionInput {
  adjustment?: string
  market: string
  day: string
  scope: Scope
  target: string
  mark: string
  rates: boolean
  reason: string
}
export interface Revision extends RevisionInput {
  id: string
  state: keyof typeof revisionStates
  proposer: string
  reviewer: string
  operator: string
  mode: 'manual' | 'timed' | ''
  due: string
  detail: string
  through: string
  prepared: boolean
  created: string
  confirmed: string
  nonce: string
  lookupBy?: string
  activeDay: string
  fills: string
  available: string
  revision: string
  rows?: RevisionRow[]
}
export interface RevisionBook {
  market: string
  connected: boolean
  busy: boolean
  items: Revision[]
  current: Current[]
  hasMore: boolean
}
export interface Rights {
  user: string
  correct: boolean
  review: boolean
  publish: boolean
  connected: boolean
}
export type Context = { current: Current } | { item: Revision }
export const changes = ['balance', 'margin', 'available'] as const
export const labels = { balance: '结算余额', margin: '占用保证金', available: '日结可用' }
const id = (s: string) => typeof s === 'string' && /^[1-9]\d*$/.test(s)
const day = (s: string) => typeof s === 'string' && /^\d{4}-\d\d-\d\d$/.test(s)
export function validMark(s: string) {
  return typeof s === 'string' && /^(0|[1-9]\d{0,9})(\.\d{1,8})?$/.test(s) && /[1-9]/.test(s)
}
export function targetOf(s: Scope, m: string, item: Current) {
  return s === 'market' ? m : item[s]
}
export function validAdjustment(raw?: string) {
  return (
    raw === undefined ||
    raw === '' ||
    (typeof raw === 'string' &&
      /^(0|-?[1-9]\d{0,9})$/.test(raw) &&
      BigInt(raw) >= -1000000000n &&
      BigInt(raw) <= 1000000000n)
  )
}
export function adjustedLots(closing: string, raw: string) {
  if (!validAdjustment(raw) || !/^\d+$/.test(closing)) return
  const lots = BigInt(closing) + BigInt(raw || '0')
  if (lots >= 0n && lots <= 1000000000n) return String(lots)
}
function validPositions(c: Current) {
  const s = c.statement
  if (
    !validAdjustment(c.adjustment) ||
    ![s.previousLots, s.opened, s.closeToday, s.closeYesterday, s.closingLots].every((value) =>
      /^(0|[1-9]\d{0,9})$/.test(value),
    )
  )
    return false
  return (
    BigInt(s.closeToday) <= BigInt(s.opened) &&
    BigInt(s.closeYesterday) <= BigInt(s.previousLots) &&
    BigInt(s.previousLots) +
      BigInt(s.opened) -
      BigInt(s.closeToday) -
      BigInt(s.closeYesterday) +
      BigInt(c.adjustment || '0') ===
      BigInt(s.closingLots)
  )
}
function validCurrent(c: Current) {
  return (
    c &&
    day(c.day) &&
    id(c.version) &&
    id(c.rateVersion) &&
    validMark(c.mark) &&
    typeof c.account === 'string' &&
    /^\d{6,18}$/.test(c.account) &&
    !!c.contract &&
    /^[A-Z]{3}$/.test(c.currency) &&
    typeof c.published === 'boolean' &&
    completeStatement(c.statement) &&
    validPositions(c)
  )
}
function validHeader(item: Revision, market: string) {
  return (
    item &&
    id(item.id) &&
    item.market === market &&
    day(item.day) &&
    validAdjustment(item.adjustment) &&
    !!item.proposer &&
    !!item.target &&
    Object.hasOwn(revisionScopes, item.scope) &&
    Object.hasOwn(revisionStates, item.state) &&
    typeof item.rates === 'boolean' &&
    (!item.mark || validMark(item.mark))
  )
}
export function validBook(v: RevisionBook | undefined, market: string): v is RevisionBook {
  return (
    !!v &&
    v.market === market &&
    typeof v.busy === 'boolean' &&
    typeof v.connected === 'boolean' &&
    Array.isArray(v.items) &&
    v.items.every((r) => validHeader(r, market)) &&
    Array.isArray(v.current) &&
    v.current.every(
      (c, i) =>
        validCurrent(c) && (c.version === '1' || id(c.revision)) && (!i || c.day < v.current[i - 1].day),
    )
  )
}
export function sameTarget(a: Revision, b: RevisionInput) {
  return (
    a.market === b.market &&
    a.day === b.day &&
    a.scope === b.scope &&
    a.target === b.target &&
    a.mark === b.mark &&
    a.rates === b.rates &&
    (a.adjustment || '0') === (b.adjustment || '0')
  )
}
export function sameBook(a: Current, b: Current) {
  return a.account === b.account && a.contract === b.contract && a.currency === b.currency
}
export function validRows(r: Revision, request: RevisionInput) {
  const rows = r.rows
  if (
    !validHeader(r, request.market) ||
    !sameTarget(r, request) ||
    !Array.isArray(rows) ||
    !rows.length ||
    rows[0]?.day !== r.day ||
    rows.at(-1)?.day !== r.through
  )
    return false
  return rows.every((row, i) => {
    if (!row || !validCurrent(row.before) || !validCurrent(row.after) || !completeStatement(row.delta))
      return false
    const { before, after, delta } = row
    if (
      before.day !== row.day ||
      after.day !== row.day ||
      !sameBook(before, after) ||
      // Adjustment lots are independent of immutable opening and closing fills.
      before.statement.opened !== after.statement.opened ||
      before.statement.closeToday !== after.statement.closeToday ||
      before.statement.closeYesterday !== after.statement.closeYesterday ||
      BigInt(after.adjustment || '0') - BigInt(before.adjustment || '0') !==
        (i ? 0n : BigInt(r.adjustment || '0')) ||
      (i === 0
        ? before.statement.previousLots !== after.statement.previousLots
        : before.statement.previousLots !== rows[i - 1].before.statement.closingLots ||
          after.statement.previousLots !== rows[i - 1].after.statement.closingLots) ||
      !sameBook(before, rows[0].before) ||
      (i > 0 && row.day <= rows[i - 1].day) ||
      BigInt(before.version) + 1n !== BigInt(after.version) ||
      (!i && targetOf(r.scope, r.market, before) !== r.target) ||
      (!i && r.mark && difference(r.mark, after.mark) !== '0')
    )
      return false
    // Only certified amounts are displayed. Reject a mismatched delta before any approval.
    return statementGroups.every((group) =>
      Object.keys(group.fields).every((k) => {
        const field = k as keyof DailyStatement
        return (
          difference(before.statement[field], after.statement[field]) === difference('0', delta[field])
        )
      }),
    )
  })
}
export function canReview(r: Revision, rights: Rights, runs: Run[]) {
  if (!rights.review || rights.user === r.proposer || r.state !== 'pending') return false
  if (!r.prepared) return true
  const original = runs.find((run) => run.day === r.through && run.market === r.market)
  return (
    !!original?.settler &&
    !!original.proposer &&
    rights.user !== original.settler &&
    rights.user !== original.proposer
  )
}
export function actionsFor(r: Revision, rights: Rights, runs: Run[]): Action[] {
  const result: Action[] = []
  if (!rights.user || !r.proposer) return result
  if (rights.correct && r.proposer === rights.user) {
    if (r.state === 'preview') result.push('submit')
    if (['preview', 'pending', 'approved', 'queued'].includes(r.state) && !r.nonce) result.push('cancel')
  }
  if (canReview(r, rights, runs)) result.push('approve', 'reject')
  if (rights.publish && rights.connected) {
    if (
      r.state === 'approved' &&
      !!r.reviewer &&
      r.reviewer !== r.proposer &&
      r.reviewer !== rights.user &&
      r.proposer !== rights.user &&
      !r.nonce
    )
      result.push('publish')
    if (r.state === 'frozen' && r.nonce) result.push('resolve')
  }
  return result
}
export function timedDue(value: string) {
  if (!/^\d{4}-\d{2}-\d{2}T\d\d:\d\d$/.test(value)) return ''
  const instant = value + ':00+08:00'
  return Number.isFinite(Date.parse(instant)) ? instant : ''
}
export function changeLabel(value: string) {
  const label = decimalLabel(value)
  return label !== '不可用' && !value.startsWith('-') && /[1-9]/.test(value) ? '+' + label : label
}
