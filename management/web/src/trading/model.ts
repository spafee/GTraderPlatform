import type { LocationQuery } from 'vue-router'
import { timestamp } from '../format'

export const tabs = {
  orders: '委托',
  fills: '成交',
  positions: '持仓',
  details: '持仓明细',
  cancels: '撤单',
  changes: '更正与冲销',
  events: '生命周期',
  reconciliation: '内外对账',
}
export type Kind = keyof typeof tabs
export const sources = { simulation: '管理端合成样本', platform: 'C++ 离线平台', run: '交易系统账户' }
export type Source = keyof typeof sources
export const venues: Record<string, string> = {
  internal: '内部撮合',
  external: '外部柜台',
  platform: '离线平台',
}
const changes = { corrected: '已更正', reversed: '已冲销' }
const orderStates = {
  filled: '全成',
  canceled: '已撤',
  rejected: '废单',
  pending: '未决',
  abnormal: '异常',
}
export const statuses: Record<Kind, Record<string, string>> = {
  orders: orderStates,
  fills: { effective: '原样有效', ...changes },
  positions: {},
  details: { effective: '原样有效', corrected: '已更正' },
  cancels: { canceled: '已撤' },
  changes,
  events: {
    submitted: '提交',
    accepted: '已受理',
    fill: '成交',
    canceled: '已撤',
    rejected: '废单',
    pending: '未决',
    abnormal: '异常',
    ...changes,
  },
  reconciliation: { matched: '一致', missing: '缺柜台', extra: '缺内部', difference: '差异' },
}
export const hints: Record<Kind, string> = {
  orders: '已成交只计有效成交量。已撤手数单独列示，废单及异常原因见明细。',
  fills: '原始成交与更正后的有效成交并列展示。已冲销记录不计入有效手数。',
  positions: '仅按当日所选范围内有效开仓成交汇总，不包含跨日持仓。',
  details: '按有效开仓成交逐笔列示。已冲销记录不计入持仓。',
  cancels: '仅包含已确认的撤单事件，按实际撤单时间与撤单手数列示。',
  changes: '更正与冲销按原始成交追溯。冲销后有效数量为零，不提供有效价格。',
  events: '按事件时刻展示。未决与异常保留原状态，事件手数不重复合计。',
  reconciliation: '外部柜台成交逐笔核对。缺少任何一侧的事实均不可认定对平。',
}
export const titles = {
  term: '交易段',
  session: '柜台会话',
  generation: '交易代',
  correction: '更正编号',
  prior: '前序版本',
  revision: '修订版本',
  event: '事件号',
  sequence: '来源序号',
  account: '账户',
  day: '交易日',
  cutoff: '截止序号',
  at: '时间（北京）',
  market: '交易所',
  product: '品种',
  contract: '合约',
  strategy: '策略',
  venue: '渠道',
  side: '方向',
  orderId: '委托编号',
  fillId: '成交编号',
  status: '状态',
  reason: '原因',
  quantity: '数量',
  price: '价格',
  filled: '已成交',
  canceled: '已撤',
  rawQuantity: '原始数量',
  rawPrice: '原始价格',
  counterQuantity: '柜台数量',
  counterPrice: '柜台价格',
  avgPrice: '平均价格',
}
export type Field = keyof typeof titles
type Step = {
  sequence: string
  kind: 'fill' | 'replace' | 'reverse'
  quantity: string
  price: string
  correction: string
  prior: string
  revision: string
  producer: string
  epoch: string
  sourceSequence: string
}
export type Row = Record<Field, string> & { trail?: Step[]; trailGap?: boolean }
export type Summary = {
  quantity: string
  filled: string
  canceled: string
  pending: number
  abnormal: number
  differences: number
}
export interface Page {
  source: Source
  day: string
  items: Row[]
  total: number
  page: number
  size: number
  asOf: string
  cutoff: string
  complete: boolean
  summary: Summary
}
const numbers = new Set<Field>([
  'quantity',
  'price',
  'filled',
  'canceled',
  'rawQuantity',
  'rawPrice',
  'counterQuantity',
  'counterPrice',
  'avgPrice',
])
export function numeric(key: Field) {
  return numbers.has(key)
}
const columns: Record<Kind, Field[]> = {
  orders: [
    'account',
    'orderId',
    'contract',
    'side',
    'status',
    'quantity',
    'filled',
    'canceled',
    'price',
    'venue',
    'strategy',
    'reason',
    'at',
    'market',
    'product',
  ],
  fills: [
    'account',
    'fillId',
    'contract',
    'side',
    'status',
    'quantity',
    'price',
    'rawQuantity',
    'rawPrice',
    'orderId',
    'reason',
    'venue',
    'strategy',
    'at',
    'market',
    'product',
  ],
  positions: ['account', 'contract', 'side', 'quantity', 'avgPrice', 'market', 'product', 'at'],
  details: [
    'account',
    'fillId',
    'contract',
    'side',
    'quantity',
    'price',
    'orderId',
    'status',
    'venue',
    'strategy',
    'at',
    'market',
    'product',
  ],
  cancels: [
    'account',
    'orderId',
    'contract',
    'side',
    'quantity',
    'at',
    'venue',
    'reason',
    'strategy',
    'market',
    'product',
  ],
  changes: [
    'account',
    'fillId',
    'contract',
    'status',
    'rawQuantity',
    'rawPrice',
    'quantity',
    'price',
    'orderId',
    'reason',
    'venue',
    'strategy',
    'at',
    'market',
    'product',
  ],
  events: [
    'account',
    'orderId',
    'at',
    'status',
    'reason',
    'quantity',
    'price',
    'fillId',
    'contract',
    'side',
    'venue',
    'strategy',
    'market',
    'product',
  ],
  reconciliation: [
    'account',
    'fillId',
    'status',
    'quantity',
    'counterQuantity',
    'price',
    'counterPrice',
    'reason',
    'contract',
    'orderId',
    'venue',
    'strategy',
    'at',
    'market',
    'product',
  ],
}
export function choices(kind: Kind, run: boolean): Record<string, string> {
  if (!run) return statuses[kind]
  if (kind === 'orders') return { ...orderStates, withdrawn: '已撤回' }
  if (kind === 'events')
    return {
      submitted: '提交',
      accepted: '已受理',
      fill: '成交',
      cancel_request: '申请撤单',
      canceled: '已撤',
      rejected: '废单',
      ...changes,
    }
  if (kind === 'reconciliation' || kind === 'positions')
    return {
      matched: '一致',
      missing: '缺观测',
      extra: '仅有观测',
      mismatch: '差异',
      duplicate: '重复',
      unknown: '未确认',
    }
  return statuses[kind]
}
export function fields(kind: Kind, run = false): Field[] {
  if (run) {
    const keys: Field[] = [
      'account',
      'term',
      ...columns[kind].filter(
        (k) =>
          ![
            'account',
            'strategy',
            'product',
            'at',
            'venue',
            'reason',
            'counterQuantity',
            'counterPrice',
          ].includes(k),
      ),
    ]
    if (kind === 'positions') keys.push('status')
    else keys.push('session')
    if (['fills', 'changes'].includes(kind)) keys.push('correction', 'revision')
    if (['events', 'cancels', 'reconciliation'].includes(kind)) keys.push('event', 'sequence')
    if (['events', 'cancels', 'reconciliation'].includes(kind)) return keys.filter((k) => k !== 'side')
    return keys
  }
  return columns[kind]
}
export function heading(kind: Kind, key: Field, run = false): string {
  if (run) {
    if (key === 'market') return '市场'
    if (key === 'account') return '交易账户'
    if (key === 'quantity' && kind === 'positions') return '净持仓手数'
    if (key === 'quantity' && kind === 'details') return '剩余手数'
    if (kind === 'reconciliation' && (key === 'quantity' || key === 'price'))
      return titles[key] + (key === 'price' ? '（跳）' : '')
    if (['price', 'avgPrice', 'rawPrice'].includes(key)) return heading(kind, key, false) + '（跳）'
  }
  if (key === 'at' && kind === 'positions') return '末笔时间（北京）'
  if (key === 'status' && kind === 'events') return '事件'
  if (key === 'quantity' && kind === 'cancels') return '撤单手数'
  if (key === 'quantity' && kind === 'orders') return '委托手数'
  if (key === 'quantity' && kind === 'positions') return '样本持仓'
  if ((key === 'quantity' || key === 'price') && kind === 'reconciliation') return '内部' + titles[key]
  if ((key === 'quantity' || key === 'price') && ['changes', 'fills', 'details'].includes(kind))
    return '有效' + titles[key]
  return titles[key]
}
export function display(kind: Kind, row: Row, key: Field, run = false) {
  const value = row[key]
  if (!value) return numeric(key) ? '不可用' : '—'
  if (key === 'status') return choices(kind, run)[value] ?? value
  if (key === 'venue') return venues[value] ?? value
  if (key === 'at') {
    const formatted = timestamp(value)
    const fraction = /T\d\d:\d\d:\d\d(\.\d+)/.exec(value)?.[1] ?? ''
    return formatted === '—' || /^\.0+$/.test(fraction) ? formatted : formatted + fraction
  }
  return value
}
export function tone(status: string) {
  if (['matched', 'filled', 'effective'].includes(status)) return 'positive'
  if (['abnormal', 'rejected', 'missing', 'extra', 'difference'].includes(status)) return 'negative'
  if (['pending', 'corrected', 'reversed'].includes(status)) return 'warn'
  return ''
}

export const exactFilters = {
  market: '交易所',
  product: '品种',
  contract: '合约',
  strategy: '策略',
  order: '委托编号',
  fill: '成交编号',
}
export function blank() {
  return {
    term: '',
    generation: '',
    cutoff: '',
    session: '',
    correction: '',
    source: 'simulation',
    day: '2026-12-25',
    account: '',
    group: '',
    venue: '',
    status: '',
    side: '',
    q: '',
    from: '',
    to: '',
    market: '',
    product: '',
    contract: '',
    strategy: '',
    order: '',
    fill: '',
  }
}
export type Filters = ReturnType<typeof blank>
export interface View {
  kind: Kind
  filters: Filters
  page: number
  malformed?: boolean
}
export function parseRoute(query: LocationQuery): View {
  const kind =
    typeof query.kind === 'string' && Object.hasOwn(tabs, query.kind) ? (query.kind as Kind) : 'orders'
  const filters = blank()
  for (const key of Object.keys(filters) as (keyof Filters)[]) {
    if (query[key] !== undefined) filters[key] = typeof query[key] === 'string' ? query[key] : ''
  }
  const page =
    typeof query.page === 'string' && /^[1-9]\d{0,5}$/.test(query.page) ? Number(query.page) : 1
  if (filters.source !== 'run' && kind === 'positions' && ['多', '空'].includes(filters.side))
    filters.side = filters.side === '多' ? '买开' : '卖开'
  const malformed =
    (query.kind !== undefined && query.kind !== kind) ||
    Object.keys(filters).some((k) => Array.isArray(query[k]))
  if (malformed) return { kind, filters, page, malformed }
  return { kind, filters, page }
}
export function routeQuery(view: View) {
  const params: Record<string, string> = { kind: view.kind }
  for (const [k, v] of Object.entries(view.filters)) if (v.trim()) params[k] = v.trim()
  if (view.page > 1) params.page = String(view.page)
  return params
}
function validDay(value: string) {
  if (!/^\d{4}-\d\d-\d\d$/.test(value)) return false
  const day = new Date(value + 'T00:00:00Z')
  return Number.isFinite(day.getTime()) && day.toISOString().slice(0, 10) === value
}
function wireTime(value: string) {
  if (!validDay(value.slice(0, 10))) return ''
  if (!/^\d{4}-\d\d-\d\dT(?:[01]\d|2[0-3]):[0-5]\d(:[0-5]\d)?$/.test(value)) return ''
  return value + (value.length === 16 ? ':00' : '') + '+08:00'
}
export function issue(view: View) {
  const f = view.filters
  if (view.malformed) return '查询链接含有重复或无效的条件，请重新选择后查询'
  if (!Object.hasOwn(sources, f.source)) return '请选择有效数据来源'
  if (!validDay(f.day)) return '请选择完整交易日'
  const run = f.source === 'run'
  if (run && (f.group || f.from || f.to || f.strategy || f.product || f.venue))
    return '该交易段未提供所选条件，请重置筛选'
  if (
    (f.session && view.kind === 'positions') ||
    (f.correction && !['fills', 'changes'].includes(view.kind))
  )
    return '该分类不支持当前柜台会话或更正编号'
  if (
    [f.generation, f.cutoff, f.session, f.correction].some((v) => v && (!run || !/^\d{1,20}$/.test(v)))
  )
    return '请核对交易代、截止序号、柜台会话及更正编号'
  if (f.term && (!run || !/^\d{1,20}$/.test(f.term))) return '请核对交易段'
  if (f.account && !(run ? /^\d{1,20}$/ : /^\d{6,18}$/).test(f.account)) return '请核对账户编号'
  if (
    f.side &&
    !(run ? (view.kind === 'positions' ? ['多', '空', '平'] : ['买', '卖']) : ['买开', '卖开']).includes(
      f.side,
    )
  )
    return '请核对交易方向'
  if (
    f.venue &&
    (!Object.hasOwn(venues, f.venue) || (f.source === 'platform') !== (f.venue === 'platform'))
  )
    return '请选择与数据来源匹配的渠道'
  if (f.status && !Object.hasOwn(choices(view.kind, run), f.status)) return '请核对当前分类的状态条件'
  if ((f.from && !wireTime(f.from)) || (f.to && !wireTime(f.to))) return '请填写完整的北京时间'
  if (f.from && f.to && wireTime(f.from) > wireTime(f.to)) return '开始时间不能晚于结束时间'
  return ''
}
export function endpoint(view: View) {
  if (issue(view)) return ''
  const params = routeQuery(view)
  delete params.kind
  if (view.filters.from) params.from = wireTime(view.filters.from)
  if (view.filters.to) params.to = wireTime(view.filters.to)
  params.page = String(view.page)
  params.size = '20'
  return '/api/trading/' + view.kind + '?' + new URLSearchParams(params)
}

export function trace(view: View, row: Row): View | undefined {
  const f = view.filters
  if (!row.account || row.day !== f.day) return
  if (f.source === 'run') {
    if (!row.term || row.status === 'extra') return
    const filters = {
      ...blank(),
      source: 'run',
      day: f.day,
      account: row.account,
      term: row.term,
      generation: row.generation || '',
      cutoff: row.cutoff || '',
      session: view.kind === 'positions' ? '' : row.session || '',
      market: row.market,
      contract: row.contract,
    }
    if (view.kind === 'positions')
      return row.status === 'matched' && row.side !== '平'
        ? { kind: 'details', page: 1, filters }
        : undefined
    if (!row.orderId) return
    const target: View = { kind: 'events', page: 1, filters: { ...filters, order: row.orderId } }
    return endpoint(view) === endpoint(target) ? undefined : target
  }
  if (view.kind === 'positions') {
    if (!row.contract || !['多', '空'].includes(row.side)) return
    return {
      kind: 'details',
      page: 1,
      filters: {
        ...f,
        account: row.account,
        market: row.market,
        product: row.product,
        contract: row.contract,
        side: row.side === '多' ? '买开' : '卖开',
        status: '',
      },
    }
  }
  if (!row.orderId || row.status === 'extra') return
  // Retain only the true order identity; fill or event filters would hide earlier states.
  const target: View = {
    kind: 'events',
    page: 1,
    filters: { ...blank(), source: f.source, day: f.day, account: row.account, order: row.orderId },
  }
  if (view.kind === 'events' && endpoint(view) === endpoint(target)) return
  return target
}
