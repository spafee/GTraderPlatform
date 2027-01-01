export const rights = {
  buy: '买入',
  sell: '卖出',
  open: '开仓',
  close: '平仓',
  closeToday: '平今',
  todayFirst: '优先平今',
  market: '市价单',
  limit: '限价单',
  condition: '条件单',
  speculation: '投机',
  hedge: '套保',
  arbitrage: '套利',
  day: '日盘',
  night: '夜盘',
  auction: '集合竞价',
  strategy: '策略交易',
  algorithm: '程序化交易',
  deposit: '入金',
  withdraw: '出金',
  overnight: '隔夜持仓',
}
export type TradePurpose = 'speculation' | 'hedge' | 'arbitrage'
export type Right = keyof typeof rights
export const sets: { name: string; keys: Right[] }[] = [
  { name: '方向与开平', keys: ['buy', 'sell', 'open', 'close', 'closeToday'] },
  { name: '普通平仓顺序', keys: ['todayFirst'] },
  { name: '委托类型', keys: ['market', 'limit', 'condition'] },
  { name: '交易用途', keys: ['speculation', 'hedge', 'arbitrage'] },
  { name: '交易时段', keys: ['day', 'night', 'auction'] },
  { name: '交易方式', keys: ['strategy', 'algorithm', 'overnight'] },
  { name: '资金操作', keys: ['deposit', 'withdraw'] },
]
export const states = { pending: '待复核', approved: '已批准', rejected: '已驳回' }
export const capFields = {
  orderLots: '单笔手数上限',
  grossLots: '合约持仓上限',
  dayLots: '当日开仓上限',
} as const
export type Caps = Partial<Record<keyof typeof capFields, string>>
export type Usage = { gross: number; day: number }
export function quantityText(c: Caps, u: Usage) {
  return (
    '委托前（手） · 单笔上限 ' +
    (c.orderLots || '未设') +
    ' · 持仓占用 ' +
    u.gross +
    ' / ' +
    (c.grossLots || '未设') +
    ' · 当日开仓占用 ' +
    u.day +
    ' / ' +
    (c.dayLots || '未设')
  )
}
export type ScopeReceipt = { mode: 'restrict' | 'independent'; grant: string; receipt: string }
export type Policy = Caps & {
  childScope?: 'restrict' | 'independent'
  manual?: boolean
  restrictCounters?: boolean
  counters?: string[]
  markets: string[]
  products: string[]
  contracts: string[]
  rights: Right[]
}
export type Template = { name: string; version: number; policy: Policy }
export type Entry = {
  revokes?: string
  command?: string
  receipt?: string
  id: string
  account: string
  revision: number
  from: string
  until: string
  template: string
  templateVersion: number
  policy: Policy
  applicant: string
  reason: string
  state: keyof typeof states
  submittedAt: string
  reviewer: string
  reviewNote: string
  reviewedAt: string | null
}
export interface Overview {
  items: Entry[]
  more: boolean
  current: Entry | null
  status: string
}
export function blank(): Policy {
  return { manual: false, markets: [], products: [], contracts: [], rights: [] }
}
export function splitCodes(value: string) {
  return [
    ...new Set(
      value
        .trim()
        .toUpperCase()
        .split(/[,，;；\s]+/)
        .filter(Boolean),
    ),
  ]
}
export function policyIssue(p: Policy) {
  for (const key of Object.keys(capFields) as (keyof Caps)[]) {
    const value = p[key]
    if (value && !/^[1-9][0-9]{0,8}$/.test(value))
      return capFields[key] + '请留空或填写 1 至 999999999 的整数'
  }
  const counters = p.counters ?? []
  if (
    p.rights.includes('todayFirst') &&
    (!p.rights.includes('close') || !p.rights.includes('closeToday'))
  )
    return '普通平仓优先平今须同时授予平仓和平今权限'
  if (p.restrictCounters || counters.length) {
    if (
      !p.restrictCounters ||
      !counters.length ||
      counters.length > 100 ||
      new Set(counters).size !== counters.length ||
      counters.some((c) => !/^[A-Za-z0-9][A-Za-z0-9_.-]{0,31}$/.test(c))
    )
      return '请指定 1 至 100 个不重复的柜台账户编号'
  }
  const codes = [p.markets, p.products, p.contracts]
  if (codes.some((list) => list.length > 100)) return '每类最多 100 个代码'
  if (codes.some((list) => list.length) && !codes.every((list) => list.length))
    return '请完整选择交易所、品种和合约，或清空三项以禁止交易'
  if (
    codes.some(
      (list, i) =>
        !(i > 0 && list.length === 1 && list[0] === '*') &&
        list.some((s) => !/^[A-Z][A-Z0-9._-]{0,23}$/.test(s)),
    )
  )
    return '请检查代码，全选只支持单独的 * 且不能用于交易所'
  return ''
}
export const policySummary = (p: Policy) => [
  { label: '交易所', after: p.markets.join('、') || '禁止交易' },
  {
    label: '品种',
    after: p.products[0] === '*' ? '所选交易所下全部品种' : p.products.join('、') || '无',
  },
  {
    label: '合约',
    after: p.contracts[0] === '*' ? '所选品种下全部合约' : p.contracts.join('、') || '无',
  },
  {
    label: '下属子账户范围',
    after:
      p.childScope === 'restrict'
        ? '仅限以下交易所、品种和合约，同时核对子账户授权'
        : p.childScope === 'independent'
          ? '取消主账户品种及合约限制，按子账户独立授权'
          : '不设置主账户范围',
  },
  {
    label: '柜台账户',
    after: p.restrictCounters ? '仅允许 ' + p.counters?.join('、') : '沿用主账户市场路由',
  },
  {
    label: '手工交易',
    after: !p.markets.length
      ? '禁止交易'
      : p.manual === undefined
        ? '允许（旧版规则）'
        : p.manual
          ? '允许'
          : '禁止',
  },
  ...(Object.keys(capFields) as (keyof Caps)[]).map((key) => ({
    label: capFields[key],
    after: p[key] ? p[key] + ' 手' : '未设账户上限',
  })),
  ...sets.map((s) => ({
    label: s.name,
    after:
      s.keys
        .filter((k) => p.rights.includes(k))
        .map((k) => rights[k])
        .join('、') || '无',
  })),
]
export const validity = (entry: Entry) => entry.from + ' 至 ' + (entry.until || '长期')
export const origin = (entry: Entry) =>
  entry.revokes
    ? '撤销授权 #' + entry.revokes
    : entry.template
      ? entry.template + ' · v' + entry.templateVersion
      : '独立设置'
export const when = (value: string) =>
  new Date(value).toLocaleString('zh-CN', { timeZone: 'Asia/Shanghai', hour12: false })
