export const types = { margin: '保证金', fee: '手续费' }
export const levels = {
  system: '系统默认',
  exchange: '交易所底线',
  product: '品种',
  contract: '合约',
  counter: '柜台账户',
  group: '账户组模板',
  master: '主账户及其子账户',
  account: '账户',
}
export const statusText = { pending: '待复核', approved: '已通过', rejected: '已驳回' }
export const choices = {
  side: { long: '多头', short: '空头' },
  hedge: { spec: '投机', hedge: '套保', arbitrage: '套利' },
  holding: { day: '日内', night: '隔夜' },
  event: { normal: '常规', delivery: '临近交割', holiday: '节假日' },
  action: {
    open: '开仓',
    close: '平仓',
    closeToday: '平今',
    closeYesterday: '平昨',
    order: '申报',
    cancel: '撤单',
    other: '其他费用',
  },
  mode: { single: '单腿', larger: '单向大边', spread: '组合' },
} satisfies Record<string, Record<string, string>>
export const labels = {
  side: '方向',
  hedge: '交易用途',
  holding: '持仓',
  event: '调整情景',
  action: '收费动作',
  mode: '保证金模式',
}
export const amounts = {
  percent: '金额比例 (%)',
  fixed: '每手固定金额',
  minimum: '最低手续费',
  discount: '减免 (%)',
  rebate: '返还 (%)',
}
export const pricingModes = {
  margin: {
    absolute: '指定标准',
    add: '交易所加点 / 定额',
    multiple: '交易所倍数',
    follow: '跟随交易所',
  },
  fee: { add: '交易所加收', absolute: '指定最终标准', multiple: '交易所倍数', follow: '跟随交易所' },
}
export const tierPeriods = { fill: '单笔', day: '当日累计', month: '当月累计' }
export type Pricing = keyof typeof pricingModes.margin
export type Options = Record<keyof typeof choices, string>
export type Tier = { lots: number; percent: string; fixed: string }
export type Rule = Options &
  Record<keyof typeof amounts, string> & {
    kind: keyof typeof types
    scope: keyof typeof levels
    target: string
    currency: string
    start: string
    end: string
    instrument: string
    pair: string
    version: number
    tiers: Tier[]
    pricing?: Pricing
    factor?: string
    tierBasis?: keyof typeof tierPeriods
  }
export interface Batch {
  id: string
  at: string
  proposer: string
  reason: string
  state: keyof typeof statusText
  reviewer: string
  decisionReason: string
  reviewedAt: string | null
  rules: Rule[]
}
export function fresh(target: string, all: boolean): Rule {
  return {
    kind: 'margin',
    scope: target || !all ? 'account' : 'exchange',
    target,
    currency: 'CNY',
    start: '',
    end: '',
    percent: '0',
    fixed: '0',
    minimum: '0',
    discount: '0',
    rebate: '0',
    instrument: '',
    pair: '',
    version: 0,
    tiers: [],
    side: 'any',
    hedge: 'any',
    holding: 'any',
    event: 'any',
    action: 'any',
    mode: 'single',
  }
}
// Legacy approved versions predate explicit pricing. Preserve their economics
// when displaying or amending them.
export function defaultPricing(r: Rule): Pricing {
  return r.kind === 'fee' && r.scope !== 'exchange' ? 'add' : 'absolute'
}
export function pricing(r: Rule): Pricing {
  return r.pricing || defaultPricing(r)
}
export function copy(r: Rule): Rule {
  return {
    ...r,
    pricing: pricing(r),
    tierBasis: r.tierBasis || 'fill',
    tiers: (r.tiers || []).map((t) => ({ ...t })),
  }
}

export function usesAmounts(r: Rule) {
  return pricing(r) === 'absolute' || pricing(r) === 'add'
}
export function canDiscount(r: Rule) {
  return r.kind === 'fee' && r.scope !== 'exchange' && pricing(r) !== 'follow'
}
export function normalize(r: Rule) {
  if (r.scope === 'exchange') r.pricing = 'absolute'
  if (r.kind === 'margin') r.action = 'any'
  if (r.kind === 'fee') r.mode = 'single'
  if (r.mode !== 'spread') r.pair = ''
  if (r.scope === 'system') r.target = ''
  if (!usesAmounts(r)) r.percent = r.fixed = '0'
  if (r.kind === 'margin' || !usesAmounts(r)) {
    r.minimum = '0'
    r.tiers = []
  }
  if (!r.tiers.length) r.tierBasis = 'fill'
  if (!canDiscount(r)) r.discount = r.rebate = '0'
  r.factor = pricing(r) === 'multiple' ? r.factor || '1' : ''
}
export function pricingNote(r: Rule) {
  if (r.scope === 'exchange') return '交易所底线单独核算，公司规则不能降低底线。'
  if (pricing(r) === 'follow') return '按交易所标准执行，不另加收。'
  if (r.kind === 'margin') {
    if (pricing(r) === 'multiple') return '将交易所保证金金额乘以倍数，倍数不得小于 1。'
    if (pricing(r) === 'add') return '例如交易所 12%，这里填 2 个百分点，合计 14%。固定金额另计。'
    return '指定公司保证金标准，与交易所底线比较，按较大值执行。'
  }
  if (pricing(r) === 'multiple')
    return '按交易所费用乘以倍数，倍数不得小于 1。减免和返还仅作用于公司部分。'
  if (pricing(r) === 'absolute')
    return '最终标准含交易所成本。先按最低费保底，减免和返还仅作用于公司部分。'
  return '在交易所费用上加收。公司部分先适用最低费，再依次减免和返还。'
}
export function title(r: Rule) {
  return [types[r.kind], levels[r.scope], r.target].filter(Boolean).join(' · ')
}
export function conditions(r: Rule) {
  return (
    [
      r.instrument,
      r.pair,
      ...(Object.keys(labels) as (keyof Options)[]).map(
        (k) => (choices[k] as Record<string, string>)[r[k]],
      ),
    ]
      .filter(Boolean)
      .join(' · ') || '全部条件'
  )
}
export function price(r: Rule) {
  const mode = pricing(r)
  if (mode === 'follow') return '跟随交易所 · ' + r.currency
  if (mode === 'multiple') return '交易所 × ' + (r.factor || '不可用') + ' · ' + r.currency
  const name =
    r.scope === 'exchange'
      ? ''
      : mode === 'absolute'
        ? r.kind === 'margin'
          ? '指定标准 · '
          : '含交易所 · '
        : '交易所 + '
  return (
    name + r.percent + '% + ' + r.fixed + ' ' + r.currency + '/' + (r.mode === 'spread' ? '组' : '手')
  )
}
export function allowed(
  r: Rule,
  user: { allAccounts: boolean; groups: string[]; accounts: string[] } | null,
) {
  return (
    !!user &&
    (user.allAccounts ||
      (r.scope === 'group' && user.groups.includes(r.target)) ||
      r.scope === 'account')
  )
}

// The batch remains intact for review, including sibling rules outside the
// list filter. Headline values must belong to the matching rule.
export function matchedRule(batch: Batch, kind: string, query: string) {
  const q = query.trim().toLowerCase()
  return (
    batch.rules.find(
      (r) =>
        (!kind || kind === r.kind) &&
        [r.target, batch.proposer, batch.reason, r.currency, r.instrument]
          .join(' ')
          .toLowerCase()
          .includes(q),
    ) ?? batch.rules[0]
  )
}
