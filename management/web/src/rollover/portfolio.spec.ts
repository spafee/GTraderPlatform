import { describe, expect, it } from 'vitest'
import {
  canPlan,
  canSelect,
  confirmedRates,
  parseAllocations,
  priceRevisions,
  validLedger,
  type Ledger,
} from './portfolio'
const row: Ledger = {
  stream: 'PF-9007199254740999',
  market: 'SHFE',
  product: 'AG',
  contract: 'AG2703',
  account: '000900719925474099',
  day: '2026-12-24',
  version: '2',
  state: 'published',
  position: '1',
  currency: 'CNY',
  allocation: '100000.00',
  balance: '100000.00',
  available: '99999.00',
  margin: '1.00',
}
const second = { ...row, stream: 'PF-2', account: '8001001' }
describe('组合账簿', () => {
  it('preserves decimal allocations and leading zeros when importing rows', () => {
    expect(
      parseAllocations('shfe, 000900719925474099, ag2703, 1.00000001\r\nSHFE\t8001001\tAG2706\t3000.00')
        .items,
    ).toEqual([
      { market: 'SHFE', account: row.account, contract: row.contract, allocation: '1.00000001' },
      { market: 'SHFE', account: second.account, contract: 'AG2706', allocation: '3000.00' },
    ])
    const first = 'SHFE 8001001 AG2706 3000'
    for (const bad of [
      'SHFE 8001001 AG2706 3010',
      'CFFEX,8001002,,100',
      'CFFEX,8001002,IF001,1,000',
      'SHFE 000000 AG1000 100',
      'SHFE 8001002 AG1000 0',
      'SHFE 8001002 AG1000 -2',
    ]) {
      const result = parseAllocations(first + '\n' + bad)
      expect(result.items).toHaveLength(0)
      expect(result.issue).toContain('第 2 行')
    }
    expect(
      parseAllocations(
        Array.from({ length: 201 }, (_, i) => 'SHFE ' + (8001001 + i) + ' AG2706 100').join('\n'),
      ).issue,
    ).toContain('200')
  })
  it('only revalues an explicit list of distinct published streams on one venue, contract and day', () => {
    expect(validLedger(row)).toBe(true)
    expect(canSelect(second, row)).toBe(true)
    expect(priceRevisions([row, second], '101', ' 原价错误 ')).toEqual(
      [row, second].map((record) => ({
        market: record.stream,
        target: record.stream,
        scope: 'market',
        day: row.day,
        mark: '101',
        rates: false,
        adjustment: '0',
        reason: '原价错误',
      })),
    )
    for (const mismatch of [
      row,
      { ...second, market: 'DCE' },
      { ...second, day: '2026-12-23' },
      { ...second, contract: 'AG2706' },
      { ...second, state: 'frozen' as const },
      { ...second, state: 'verifying' as const },
      { ...second, state: 'prepared' as const },
    ])
      expect(priceRevisions([row, mismatch], '100', '校价')).toEqual([])
  })
  it('only plans registered ledgers with a matching account, currency, opening and price basis', () => {
    const fresh = { ...row, day: '', version: '', state: 'registered' as const }
    expect(canPlan(fresh)).toBe(true)
    expect(canPlan(row)).toBe(false)
    expect(canPlan({ ...fresh, contract: 'AG2706' }, fresh)).toBe(false)
    const current = {
      account: fresh.account,
      contract: fresh.contract,
      currency: fresh.currency,
      opening: '100000',
      priceRevision: '1',
      fillPrice: '99',
      version: '1',
      day: row.day,
      mark: '101',
      riskMargin: '150.00',
      settlementMargin: '153.50',
      openFee: '1.00',
      closeTodayFee: '',
      closeYesterdayFee: '2.00',
      marginSource: '1',
      feeSource: '2',
    }
    const rates = { current, next: { ...current, version: '2', day: '2026-12-25', fillPrice: '101' } }
    expect(confirmedRates(fresh, row.day, '99.0', rates)).toBe(true)
    for (const mismatch of [
      { ...fresh, account: second.account },
      { ...fresh, allocation: '1' },
      { ...fresh, currency: 'USD' },
    ])
      expect(confirmedRates(mismatch, row.day, '99.0', rates)).toBe(false)
    expect(confirmedRates(fresh, row.day, '98', rates)).toBe(false)
  })
})
