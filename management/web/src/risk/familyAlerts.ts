export type Bucket = {
  account: string
  trader: string
  contract: string
  currency: string
  orders: number
  working: number
  executed: number
  pending: number
  rejected: number
}
export type Member = {
  account: string
  base: string
  remaining?: string
  margin?: string
  held?: string
  fee?: string
  floating?: string
  dynamicEquity?: string
  riskPercent?: string
  riskLineWarning?: string
  riskLines?: { market: string; version: string; day: string; threshold: string; reached: boolean }[]
  valuationWarning?: string
  valuationAt?: string
  confirmedNet?: string
  lossLimit?: string
  lossCase?: string
  lossReached?: boolean
  cashShort?: boolean
  equityNonPositive?: boolean
  marginReached?: boolean
  lossWarning?: string
  pending?: number
  warning?: string
  positionWarning?: string
  quantityWarning?: string
}
export type Monitor = {
  master: string
  currency: string
  at: string
  pin: string
  basis: string
  remaining: string
  members: Member[]
  performance?: import('./performance').Performance[] | null
  buckets: Bucket[]
  settlements?: {
    market: string
    day: string
    calendarVersion: string
    ownerCut: string
    revision: string
  }[]
}
export const filters = ['全部', '风险预警', '待撤', '拒单', '待核对'] as const
export type Filter = (typeof filters)[number]

// Use the core's exact comparisons. Display percentages can round up to 100%.
export function classify(data?: Monitor) {
  const pendingByAccount = new Map<string, number>()
  const rejects = new Map<string, number>()
  for (const b of data?.buckets ?? []) {
    pendingByAccount.set(b.account, (pendingByAccount.get(b.account) ?? 0) + b.pending)
    rejects.set(b.account, (rejects.get(b.account) ?? 0) + b.rejected)
  }
  return (data?.members ?? []).map((m) => {
    const tags: Filter[] = ['全部']
    const notes: string[] = []
    if (!data?.basis) {
      if (m.cashShort) notes.push('资金不足')
      if (m.lossReached) notes.push('亏损触限')
      if (m.equityNonPositive) notes.push('权益非正')
      if (m.marginReached) notes.push('保证金占比 ≥ 100%')
      for (const line of m.riskLines ?? [])
        if (line.reached) notes.push(line.market + ' 风险度 ≥ ' + line.threshold + '%')
      if (notes.length) tags.push('风险预警')
    }
    const pending = m.pending ?? pendingByAccount.get(m.account)
    if (pending) {
      tags.push('待撤')
      notes.push('待撤 ' + pending + ' 笔')
    }
    const rejected = rejects.get(m.account)
    if (rejected) {
      tags.push('拒单')
      notes.push('拒单 ' + rejected + ' 笔')
    }
    if (
      data?.basis ||
      m.remaining == null ||
      m.confirmedNet == null ||
      m.dynamicEquity == null ||
      m.pending == null ||
      (m.riskPercent == null && !m.equityNonPositive) ||
      m.quantityWarning ||
      m.positionWarning ||
      (m.lossWarning && !m.lossReached) ||
      (m.warning && !m.cashShort) ||
      m.riskLineWarning ||
      (m.valuationWarning && !m.marginReached && !m.equityNonPositive)
    ) {
      tags.push('待核对')
      notes.push('待核对')
    }
    return { ...m, pending, tags, summary: notes.join(' · ') || '无上述预警' }
  })
}
