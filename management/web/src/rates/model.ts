export const types = { margin: '保证金', fee: '手续费' }
export const levels = {
  system: '系统默认',
  exchange: '交易所底线',
  product: '品种',
  contract: '合约',
  group: '账户组模板',
  account: '账户',
}
export const statusText = { pending: '待复核', approved: '已通过', rejected: '已驳回' }
export const choices = {
  side: { long: '多头', short: '空头' },
  hedge: { spec: '投机', hedge: '套保' },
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
  hedge: '投保',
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
export function copy(r: Rule): Rule {
  return { ...r, tiers: (r.tiers || []).map((t) => ({ ...t })) }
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
  return r.percent + '% + ' + r.fixed + ' ' + r.currency + '/' + (r.mode === 'spread' ? '组' : '手')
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
