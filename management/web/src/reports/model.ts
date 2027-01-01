import { by as performanceAxes, type Axis } from '../risk/performance'
import { actions, sources, scopes } from '../risk/model'
import { format } from '../ledger/model'
import { timestamp } from '../format'
import { groupKinds } from '../accounts/directory'

export const periods = { day: '日', week: '周', month: '月', quarter: '季', year: '年' }
export type Period = keyof typeof periods
export type Column = { key: string; label: string; unit: string; note: string }
export type Kind = {
  key: string
  label: string
  note: string
  dimensions: Column[]
  metrics: Column[]
  defaultGroups: string[]
  defaultMetric: string
}
export type Options = { groups: string[]; kinds: Kind[]; canExport: boolean }
export type Query = {
  kind: string
  from: string
  to: string
  period: Period
  groups: string[]
  filters: Record<string, string>
  detail: boolean
}
export type Row = Record<string, string>
export type Result = {
  columns: Column[]
  items: Row[]
  total: number
  page: number
  size: number
  revision: string
  note: string
}
export type Request = { query: Query; page: number; revision: string }
export type Plan = { id: string; name: string; query: Query; createdAt: string }
export const jobStates = {
  queued: '排队中',
  running: '生成中',
  ready: '可下载',
  failed: '已失败',
  expired: '已过期',
}
export type Job = {
  id: string
  query: Query
  state: keyof typeof jobStates
  createdAt: string
  finishedAt: string
  expiresAt: string
  rows: number
  error: string
}
const values: Record<string, Record<string, string>> = {
  riskAction: actions,
  riskSource: sources,
  riskScope: scopes,
  groupType: Object.fromEntries([...groupKinds, '未分类'].map((value) => [value, value])),
  orderStatus: { filled: '全成', rejected: '废单', abnormal: '异常', canceled: '已撤', pending: '未决' },
  fillStatus: { effective: '原样有效', reversed: '已冲销', corrected: '已更正' },
  venue: { internal: '内部撮合', external: '外部柜台' },
  state: {
    approved: '已批准',
    pending: '待复核',
    rejected: '已驳回',
    corrected: '已更正',
    reversed: '已冲销',
    effective: '原样有效',
    matched: '一致',
    extra: '缺内部',
    missing: '缺柜台',
    difference: '差异',
  },
  scope: { trial: '首次试算', correction: '试算价更正', recalc: '重算' },
}
export function options(kind: string, key: string): Record<string, string> | undefined {
  if (key === 'state') {
    const keys =
      kind === 'settlement' || kind === 'riskEvents'
        ? ['approved', 'pending', 'rejected']
        : ['matched', 'extra', 'missing', 'difference']
    return Object.fromEntries(keys.map((k) => [k, values.state[k]]))
  }
  if (key === 'side' && kind === 'runPositions') return { 多: '多', 空: '空', 平: '平' }
  if (key === 'side' && kind === 'runFills') return { buy: '买', sell: '卖' }
  if (key === 'side')
    return kind === 'positions' ? { 多: '多', 空: '空' } : { 买开: '买开', 卖开: '卖开' }
  return values[key]
}
export function label(col: Column) {
  return col.label + (col.unit ? '（' + col.unit + '）' : '')
}
export function dimension(key: string, value: string) {
  return value ? (values[key]?.[value] ?? value) : '不可用'
}
export function numeric(kind: Kind, key: string) {
  return (
    kind.metrics.some((metric) => metric.key === key) ||
    ['rawPrice', 'counterPrice', 'avgPrice', 'price', 'rawLots', 'multiplier', 'fxRate'].includes(key)
  )
}
export function display(kind: Kind, key: string, value: string) {
  if (!value) return '不可用'
  if (key === 'updatedAt') {
    const at = timestamp(value)
    const precision = value.match(/(\.\d+)Z$/)?.[1] ?? ''
    return at === '—' ? '不可用' : at + precision + ' 北京时间'
  }
  if (!numeric(kind, key)) return dimension(key, value)
  return /^-?\d+(\.\d+)?$/.test(value) ? format(value) : '不可用'
}
export function fixedPeriod(key: string): Period | undefined {
  return key === 'daily' ? 'day' : key === 'monthly' ? 'month' : undefined
}
export function fresh(kind: Kind, businessDay?: string): Query {
  return {
    kind: kind.key,
    from: businessDay ? businessDay.slice(0, 8) + '01' : '2026-12-01',
    to: businessDay ?? '2026-12-25',
    period: fixedPeriod(kind.key) ?? 'day',
    groups: [...kind.defaultGroups],
    filters: {},
    detail: false,
  }
}
export function copy(q: Query): Query {
  return {
    ...q,
    groups: [...q.groups],
    filters: Object.fromEntries(
      Object.entries(q.filters ?? {})
        .map(([key, value]) => [key, value.trim()] as const)
        .filter(([, value]) => !!value)
        .sort(([a], [b]) => a.localeCompare(b)),
    ),
  }
}
export function signature(q: Query) {
  const { kind, from, to, period, groups, filters, detail } = copy(q)
  return JSON.stringify({ kind, from, to, period, groups, filters, detail })
}
function validDay(day: string) {
  return (
    /^\d{4}-\d\d-\d\d$/.test(day) &&
    Number.isFinite(Date.parse(day)) &&
    new Date(day).toISOString().slice(0, 10) === day
  )
}
export function issue(q: Query, kind: Kind) {
  if (q.kind !== kind.key) return '当前报表不可用'
  if (!validDay(q.from) || !validDay(q.to) || q.from > q.to) return '请核对起止交易日'
  if (Date.parse(q.to) - Date.parse(q.from) >= 366 * 86400000)
    return '单次报表限 366 个自然日，请缩短区间'
  if (!Object.hasOwn(periods, q.period) || (fixedPeriod(kind.key) && q.period !== fixedPeriod(kind.key)))
    return '请核对统计周期'
  const keys = kind.dimensions.map((item) => item.key)
  if (!q.groups.length || q.groups.length > 5 || new Set(q.groups).size !== q.groups.length)
    return '请按分组顺序选择 1 至 5 个不同维度'
  if ([...q.groups, ...Object.keys(q.filters)].some((key) => !keys.includes(key)))
    return '本报表不支持部分维度，请重设查询'
  if (keys.includes('currency') && !q.groups.includes('currency')) return '本报表必须按币种分组'
  if (
    ['runCosts', 'runBalances', 'runPositions'].includes(q.kind) &&
    (!q.groups.includes('account') || !q.groups.includes('term'))
  )
    return '此报表需保留交易账户和交易段'
  if (
    q.filters.account &&
    !(kind.key.startsWith('run') ? /^\d{1,20}$/ : /^\d{6,18}$/).test(q.filters.account)
  )
    return '请核对账户编号'
  if (
    q.filters.currency &&
    !/^[A-Z]{3}$/.test(q.filters.currency) &&
    !(q.filters.currency === '未标明' && ['fills', 'positions'].includes(q.kind))
  )
    return '请输入三位大写币种代码'
  if (q.filters.period && !validDay(q.filters.period)) return '请核对自然周期起始日期'
  return ''
}
export function drill(q: Query, row: Row) {
  if (q.detail || !q.groups.length) return
  const next = copy(q)
  for (const key of next.groups) {
    if (!row[key] || (next.filters[key] && row[key] !== next.filters[key])) return
    next.filters[key] = row[key]
  }
  next.detail = true
  return next
}
export function groupLabel(kind: Kind, key: string) {
  return kind.dimensions.find((item) => item.key === key)?.label ?? key
}
export const periodAxes = {
  master: '主账户',
  account: '交易账户',
  market: '交易所',
  contract: '合约',
  counter: '柜台账户',
}
export function summary(q: Query, kinds: Kind[]) {
  if (q.kind === 'deskPerformance')
    return [
      '成交业绩',
      q.from,
      '主账户 ' + q.filters.master,
      q.filters.currency,
      '按' + performanceAxes[q.groups[0] as Axis],
    ].join('　')
  if (q.kind === 'familyPeriod')
    return [
      '跨日结算分析',
      q.from + ' 至 ' + q.to,
      '按' + periodAxes[q.groups[0] as keyof typeof periodAxes] + '及币种',
    ].join('　')
  const kind = kinds.find((entry) => entry.key === q.kind)
  if (!kind) return '报表不可用'
  const groups = q.groups.map((key) => groupLabel(kind, key)).join(' / ')
  const criteria = Object.entries(copy(q).filters).map(
    ([key, value]) => groupLabel(kind, key) + ' ' + dimension(key, value),
  )
  return [
    kind.label,
    q.from + ' 至 ' + q.to,
    '按' + periods[q.period] + ' · ' + groups,
    q.detail ? '明细' : '汇总',
    ...criteria,
  ].join('　')
}
export function points(q: Query, rows: Row[], metric: string, currency: string) {
  if (q.detail) return []
  const multi = q.groups.includes('currency')
  return rows
    .filter((row) => !multi || (!!currency && row.currency === currency))
    .map((row) => ({
      label: q.groups.map((key) => dimension(key, row[key])).join(' · '),
      axisLabel: q.groups
        .filter((key) => key !== 'currency' || q.groups.length === 1)
        .slice(0, 2)
        .map((key) => dimension(key, row[key]))
        .join('\n'),
      value: row[metric] ?? '',
    }))
}
