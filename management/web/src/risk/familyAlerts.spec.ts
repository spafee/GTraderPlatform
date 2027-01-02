import { describe, it, expect } from 'vitest'
import { classify, type Monitor } from './familyAlerts'
const member = {
  account: 'A',
  base: '100',
  remaining: '0',
  pending: 0,
  confirmedNet: '0',
  dynamicEquity: '100',
  riskPercent: '100.0000',
}
const data: Monitor = {
  master: 'A',
  currency: 'CNY',
  at: 't',
  pin: 'p',
  basis: '',
  remaining: '0',
  members: [member],
  buckets: [],
}
describe('模拟主子预警', () => {
  it('只按未舍入判定，权益非正无需风险度', () => {
    const rows = classify({
      ...data,
      members: [
        member,
        { ...member, marginReached: true },
        { ...member, equityNonPositive: true, dynamicEquity: '0', riskPercent: undefined },
      ],
    })
    expect(rows.map((m) => m.summary)).toEqual(['无上述预警', '保证金占比 ≥ 100%', '权益非正'])
  })
  it('待撤与拒单可同时存在，按账户累计含未定币种拒单', () => {
    const b = {
      account: 'A',
      trader: 'T',
      currency: '',
      contract: 'X',
      orders: 2,
      working: 0,
      executed: 0,
      pending: 0,
      rejected: 2,
    }
    const rows = classify({
      ...data,
      members: [{ ...member, cashShort: true, pending: 3, lossReached: true, dynamicEquity: undefined }],
      buckets: [b, { ...b, currency: 'CNY' }, { ...b, account: 'B' }],
    })
    expect(rows[0].tags).toEqual(['全部', '风险预警', '待撤', '拒单', '待核对'])
    expect(rows[0].summary).toContain('拒单 4 笔')
  })
  it('核心冻结后从原委托按账户汇总待撤', () => {
    const b = {
      account: 'A',
      trader: 'T',
      currency: 'CNY',
      contract: 'X',
      orders: 2,
      working: 2,
      executed: 0,
      pending: 1,
      rejected: 0,
    }
    const [row] = classify({
      ...data,
      basis: '核心已冻结',
      members: [{ ...member, pending: undefined }],
      buckets: [b, { ...b, trader: 'T2' }, { ...b, account: 'B' }],
    })
    expect(row.tags).toEqual(['全部', '待撤', '待核对'])
    expect(row.pending).toBe(2)
    expect(row.summary).toContain('待撤 2 笔')
  })
  it('资金基准变化后不将历史触限显示成当前预警', () => {
    expect(
      classify({ ...data, basis: '资金已变化', members: [{ ...member, lossReached: true }] })[0].tags,
    ).toEqual(['全部', '待核对'])
  })
})

it('按各持仓市场的精确结果标记达线并在核对失败时抑制告警', () => {
  const m = {
    ...member,
    riskPercent: '33.3333',
    riskLines: [
      { market: 'DCE', version: '2', day: '2026-12-25', threshold: '33.33333333', reached: true },
      { market: 'CFFEX', version: '3', day: '2026-12-25', threshold: '33.33333334', reached: false },
    ],
  }
  const row = classify({ ...data, members: [m] })[0]
  expect(row.summary).toContain('DCE 风险度 ≥ 33.33333333%')
  expect(row.summary).not.toContain('CFFEX')
  expect(classify({ ...data, basis: '待核对', members: [m] })[0].summary).not.toContain('DCE')
})
