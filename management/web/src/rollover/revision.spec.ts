import { describe, expect, it } from 'vitest'
import { type DailyStatement } from './ledger'
import { marketTime } from './marketTime'
import {
  actionsFor,
  adjustedLots,
  validAdjustment,
  changeLabel,
  timedDue,
  validBook,
  validRows,
  validMark,
  type Revision,
  type Current,
  type RevisionRow,
  type Rights,
} from './revision'
import type { Run } from './schedule'

function pair() {
  const statement: DailyStatement = {
    opening: '999999999999.01',
    previousLots: '0',
    opened: '1',
    closeToday: '0',
    closeYesterday: '0',
    closingLots: '1',
    holdingPnl: '1.00',
    closePnl: '0.00',
    fee: '1.00',
    margin: '1.00',
    balance: '999999999999.01',
    equity: '999999999999.01',
    available: '999999999998.01',
    exchangeCost: '0.00',
    companyIncome: '1.00',
    discount: '0.00',
    rebate: '0.00',
  }
  const day = '2026-12-24'
  const before: Current = {
    day,
    version: '1',
    account: '000900719925474099',
    contract: 'AG2703',
    currency: 'CNY',
    group: '甲组',
    published: true,
    revision: '',
    mark: '100',
    rateVersion: '900719925474099999',
    statement,
  }
  const after = {
    ...before,
    version: '2',
    mark: '101',
    statement: {
      ...statement,
      holdingPnl: '2.00',
      margin: '1.01',
      balance: '1000000000000.01',
      equity: '1000000000000.01',
      available: '999999999999.00',
    },
  }
  const delta = Object.fromEntries(
    Object.keys(statement).map((k) => [k, '0']),
  ) as unknown as DailyStatement
  Object.assign(delta, {
    holdingPnl: '1.00',
    margin: '0.01',
    balance: '1.00',
    equity: '1.00',
    available: '0.99',
  })
  const row: RevisionRow = { day, before, after, delta }
  const job: Revision = {
    day,
    id: '123',
    market: 'SHFE',
    scope: 'account',
    target: before.account,
    mark: '101.0',
    rates: false,
    reason: '结算价错误',
    state: 'preview',
    proposer: 'maker',
    reviewer: '',
    operator: '',
    mode: '',
    due: '',
    detail: '',
    through: day,
    prepared: false,
    created: '',
    confirmed: '',
    nonce: '',
    activeDay: '',
    fills: '',
    available: '',
    revision: '',
    rows: [row],
  }
  return { job, row }
}
describe('结算更正', () => {
  it('keeps decimal amounts, accepts only a contiguous target with verified balances for display', () => {
    const { job, row } = pair()
    expect(validRows(job, job)).toBe(true)
    expect(changeLabel(row.delta.available)).toBe('+0.99')
    expect(changeLabel('-1000.00123456')).toBe('-1,000.00123456')
    expect(changeLabel('0.00')).toBe('0.00')
    expect(changeLabel('')).toBe('不可用')
    expect(validRows(job, { ...job, market: 'SIMX' })).toBe(false)
    expect(validRows({ ...job, rows: [row, row] }, job)).toBe(false)
    for (const bad of [
      { ...row, day: '2026-12-25' },
      { ...row, after: { ...row.after, version: '3' } },
      { ...row, after: { ...row.after, mark: '102' } },
      { ...row, after: { ...row.after, account: '8001003' } },
      { ...row, delta: { ...row.delta, margin: '0.02' } },
      { ...row, delta: { ...row.delta, closingLots: '' } },
    ])
      expect(validRows({ ...job, rows: [bad] }, job)).toBe(false)
  })
  it('validates the position correction separately from unchanged executions and carries the delta to the next day', () => {
    const { job, row } = pair()
    job.adjustment = '2'
    row.after.adjustment = '2'
    row.after.statement.closingLots = '3'
    row.delta.closingLots = '2'
    expect(validRows(job, job)).toBe(true)
    expect(validRows(job, { ...job, adjustment: '-2' })).toBe(false)
    const later = structuredClone(row)
    later.before.day = later.after.day = later.day = job.through = '2026-12-25'
    later.before.statement.previousLots = '1'
    later.after.statement.previousLots = '3'
    later.delta.previousLots = '2'
    later.before.statement.closingLots = '2'
    later.after.statement.closingLots = '4'
    later.after.adjustment = '0'
    job.rows = [row, later]
    expect(validRows(job, job)).toBe(true)
    later.after.statement.opened = '2'
    later.after.adjustment = '-1'
    later.delta.opened = '1'
    expect(validRows(job, job)).toBe(false)
  })
  it('accepts only bounded signed whole lots with nonnegative adjusted inventory', () => {
    expect(adjustedLots('12', '-12')).toBe('0')
    expect(adjustedLots('12', '-13')).toBeUndefined()
    expect(adjustedLots('12', '1000000000')).toBeUndefined()
    expect(adjustedLots('12', '')).toBe('12')
    expect(adjustedLots('0', '1000000000')).toBe('1000000000')
    for (const bad of ['1.0', '-0', '+2', '02', '-01', 'e5', '1e5', '1000000001', '-1000000001'])
      expect(validAdjustment(bad)).toBe(false)
  })
  it('ignores foreign or uncertain current versions', () => {
    const { job, row } = pair()
    const book = {
      market: 'SHFE',
      items: [job],
      busy: true,
      connected: true,
      current: [row.before],
      hasMore: false,
    }
    expect(validBook(book, 'SHFE')).toBe(true)
    expect(validBook(book, 'CFFEX')).toBe(false)
    expect(validBook({ ...book, current: [row.after] }, 'SHFE')).toBe(false)
    expect(validBook({ ...book, current: [{ ...row.after, revision: '1' }] }, 'SHFE')).toBe(true)
  })
  it('separates applicants, independent review, delegated publication, scheduled withdrawal and frozen receipt lookup', () => {
    const { job } = pair()
    const rights: Rights = { user: 'maker', correct: true, publish: true, review: true, connected: true }
    expect(actionsFor(job, rights, [])).toEqual(['submit', 'cancel'])
    job.state = 'pending'
    expect(actionsFor(job, rights, [])).toEqual(['cancel'])
    rights.user = 'reviewer'
    expect(actionsFor(job, rights, [])).toEqual(['approve', 'reject'])
    job.prepared = true
    const run = { day: job.day, market: job.market, settler: 'ops', proposer: 'plan' } as Run
    expect(actionsFor(job, rights, [])).toEqual([])
    expect(actionsFor(job, rights, [run])).toEqual(['approve', 'reject'])
    for (const user of ['ops', 'plan']) expect(actionsFor(job, { ...rights, user }, [run])).toEqual([])
    job.state = 'approved'
    job.reviewer = 'reviewer'
    expect(actionsFor(job, rights, [])).toEqual([])
    expect(actionsFor(job, { ...rights, user: 'maker' }, [])).toEqual(['cancel'])
    rights.user = 'supervisor'
    expect(actionsFor(job, rights, [])).toEqual(['publish'])
    expect(actionsFor(job, { ...rights, publish: false }, [])).toEqual([])
    expect(actionsFor(job, { ...rights, connected: false }, [])).toEqual([])
    job.state = 'queued'
    expect(actionsFor(job, { ...rights, user: 'maker' }, [])).toEqual(['cancel'])
    job.nonce = 'original'
    expect(actionsFor(job, { ...rights, user: 'maker' }, [])).toEqual([])
    job.state = 'frozen'
    expect(actionsFor(job, rights, [])).toEqual(['resolve'])
    for (const state of ['stale', 'failed', 'cancelled', 'applied', 'rejected', 'running'] as const)
      expect(actionsFor({ ...job, state }, rights, [])).toEqual([])
  })
  it('uses an explicit offset for Beijing time and distinct market instants at the DST fold', () => {
    const local = marketTime('America/New_York')
    expect(timedDue('2026-11-01T13:30')).toBe('2026-11-01T13:30:00+08:00')
    expect(local(timedDue('2026-11-01T13:30'))).toMatch(/01:30:00 GMT[-−]4/)
    expect(local(timedDue('2026-11-01T14:30'))).toMatch(/01:30:00 GMT[-−]5/)
    expect(timedDue('')).toBe('')
    expect(local('')).toBe('—')
    expect(validMark('0.00000001')).toBe(true)
    for (const mark of ['0', '0.000', '1e5', '-1', '0.000000001']) expect(validMark(mark)).toBe(false)
  })
})
