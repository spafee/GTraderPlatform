import { describe, expect, it } from 'vitest'
import {
  queueHint,
  queueSummary,
  allowed,
  canReview,
  display,
  draftOf,
  sameScope,
  validate,
  type Run,
  type Version,
} from './schedule'

it('tracks remaining cutoff capacity and prioritizes frozen receipts over posting', () => {
  expect(queueSummary({ count: 3, limit: 3, oldest: '2027-01-01' })).toContain('截止容量已满')
  expect(queueSummary({ count: 1, limit: 3, oldest: '2027-01-03' })).toContain('还可截止 2 批')
  const r = {
    steps: { cutoff: 'done', roll: 'waiting', settle: 'waiting', publish: 'waiting' },
    plan: draftOf(),
  } as Run
  expect(queueHint(r, false)).toContain('结算')
  expect(queueHint(r, true)).toContain('更正')
  r.steps.settle = 'running'
  expect(queueHint(r, false)).toContain('等待回执')
  r.steps.settle = 'done'
  expect(queueHint(r, false)).toContain('凭据')
  r.steps.publish = 'frozen'
  expect(queueHint(r, true)).toContain('勿重发')
})

describe('分市场计划', () => {
  it('uses a separate draft and handles overnight clock order relative to the market day', () => {
    const base = draftOf()
    const draft = draftOf(base)
    draft.cutoff = { mode: 'timed', offset: -1, clock: '23:59' }
    draft.roll = { mode: 'timed', offset: 1, clock: '00:02' }
    draft.settle = { mode: 'timed', offset: 0, clock: '00:00' }
    draft.publish = { mode: 'timed', offset: 0, clock: '00:01' }
    expect(display(draft.cutoff)).toBe('前一日 23:59')
    expect(validate(draft)).toBe('')
    draft.publish.offset = -1
    expect(validate(draft)).toContain('不能早于')
    draft.publish.offset = 0
    draft.settle.clock = '00:02'
    expect(validate(draft)).toContain('不能早于结算')
    draft.roll.clock = '24:00'
    expect(validate(draft)).toContain('日切')
    draft.roll.mode = 'immediate'
    expect(validate(draft)).toContain('日切')
    expect(base).toEqual(draftOf())
  })
  it('pairs the daily base independently of the start date and special bases by day', () => {
    const v = { scope: 'daily', day: '2027-01-01', state: 'pending', proposer: 'operator' } as Version
    expect(sameScope(v, 'daily', '2027-01-02')).toBe(true)
    expect(sameScope(v, 'special', v.day)).toBe(false)
    expect(sameScope({ ...v, scope: 'special' }, 'special', '2027-01-02')).toBe(false)
    expect(canReview(v, 'operator')).toBe(false)
    expect(canReview(v, 'reviewer')).toBe(true)
    expect(canReview({ ...v, state: 'active' }, 'reviewer')).toBe(false)
  })
})

describe('结算复核与执行', () => {
  const user = { username: 'checker', execute: true, review: true, connected: true }
  const binding = { account: '000900719925474099', contract: 'IF2701', fillPrice: '4000' }
  const tariff = {
    ...binding,
    version: '100012345678901235',
    currency: 'CNY',
    day: '2026-12-25',
    mark: binding.fillPrice,
    priceRevision: '2',
    opening: '1000.00',
    settlementMargin: '120.00',
    riskMargin: '120.00',
    openFee: '0.00',
    closeTodayFee: '',
    closeYesterdayFee: '',
    feeSource: '交易所批次 1',
    marginSource: '交易所批次 2',
  }
  const run = {
    day: tariff.day,
    next: '2026-12-28',
    binding,
    rates: { current: tariff, next: { ...tariff, day: '2026-12-28' } },
    statement: {
      previousLots: '0',
      opened: '1',
      closeToday: '0',
      closeYesterday: '0',
      closingLots: '1',
      opening: '1000.00',
      holdingPnl: '0.00',
      closePnl: '0.00',
      fee: '0.00',
      balance: '1000.00',
      equity: '1000.00',
      margin: '120.00',
      available: '880.00',
      exchangeCost: '0.00',
      companyIncome: '0.00',
      rebate: '0.00',
      discount: '0.00',
    },
    plan: draftOf(),
    steps: { cutoff: 'done', roll: 'waiting', settle: 'done', publish: 'waiting' },
    proposer: 'maker',
    settler: 'operator',
    evidence: 'lots=1',
    reviewer: '',
  } as Run
  it('requires approved rates and a certified statement but keeps frozen results queryable', () => {
    for (const patch of [
      { rates: undefined },
      { binding: undefined },
      { day: '2026-12-24' },
      { next: '2026-12-29' },
      { binding: { ...binding, account: '8001001' } },
    ]) {
      const changed = { ...run, ...patch }
      expect(allowed(changed, 'approve', user)).toBe(false)
      expect(allowed(changed, 'roll', user)).toBe(false)
      expect(allowed({ ...changed, steps: { ...run.steps, settle: 'frozen' } }, 'resolve', user)).toBe(
        true,
      )
    }
    expect(allowed({ ...run, statement: undefined }, 'approve', user)).toBe(false)
    expect(allowed({ ...run, statement: { ...run.statement!, fee: '' } }, 'approve', user)).toBe(false)
    expect(allowed({ ...run, statement: undefined }, 'roll', user)).toBe(true)
  })
  it('allows an independent reviewer, and waits for review before manual publish', () => {
    expect(allowed(run, 'publish', user)).toBe(false)
    expect(allowed(run, 'approve', user)).toBe(true)
    expect(allowed({ ...run, evidence: '' }, 'approve', user)).toBe(false)
    for (const username of ['operator', 'maker', ''])
      expect(allowed(run, 'approve', { ...user, username })).toBe(false)
    const approved = { ...run, reviewer: 'checker' }
    expect(allowed(approved, 'publish', user)).toBe(false)
    expect(allowed(approved, 'publish', { ...user, username: 'operator' })).toBe(true)
    expect(allowed(approved, 'approve', user)).toBe(false)
    for (const mode of ['timed', 'immediate'] as const) {
      const plan = draftOf()
      plan.publish.mode = mode
      expect(allowed({ ...approved, plan }, 'publish', { ...user, username: 'operator' })).toBe(false)
    }
  })
  it('keeps independent manual operations available when another step is frozen', () => {
    for (const step of ['settle', 'publish'] as const) {
      const changed = { ...run, steps: { ...run.steps, [step]: 'frozen' } }
      expect(allowed(changed, 'roll', user)).toBe(true)
      expect(allowed(changed, 'resolve', user)).toBe(true)
      expect(allowed(changed, step, user)).toBe(false)
    }
    const changed = { ...run, steps: { ...run.steps, roll: 'frozen' as const } }
    expect(allowed(changed, 'approve', user)).toBe(true)
    expect(allowed({ ...changed, reviewer: 'other' }, 'publish', user)).toBe(true)
    expect(allowed({ ...changed, steps: { ...changed.steps, settle: 'waiting' } }, 'settle', user)).toBe(
      true,
    )
  })
  it('holds only the original settlement, review and publication while a correction is pending', () => {
    const held = { ...user, holdSettlement: true }
    const waiting: Run = { ...run, steps: { ...run.steps, settle: 'waiting' } }
    const approved = { ...run, reviewer: 'other' }
    expect(allowed(waiting, 'settle', user)).toBe(true)
    expect(allowed(waiting, 'settle', held)).toBe(false)
    expect(allowed(run, 'approve', held)).toBe(false)
    expect(allowed(approved, 'publish', held)).toBe(false)
    expect(allowed(approved, 'roll', held)).toBe(true)
    expect(allowed({ ...run, steps: { ...run.steps, cutoff: 'waiting' } }, 'cutoff', held)).toBe(true)
    expect(allowed({ ...run, steps: { ...run.steps, publish: 'frozen' } }, 'resolve', held)).toBe(true)
  })
  it('blocks disconnected or duplicate actions on a queued, running, done or frozen step', () => {
    expect(allowed(run, 'roll', user)).toBe(true)
    expect(allowed(run, 'roll', { ...user, connected: false })).toBe(false)
    expect(allowed(run, 'roll', { ...user, execute: false })).toBe(false)
    expect(allowed(run, 'resolve', user)).toBe(false)
    expect(allowed({ ...run, steps: { ...run.steps, cutoff: 'waiting' } }, 'roll', user)).toBe(false)
    for (const roll of ['queued', 'running', 'done', 'frozen'] as const) {
      const changed = { ...run, steps: { ...run.steps, roll } }
      expect(allowed(changed, 'roll', user)).toBe(false)
      expect(allowed(changed, 'resolve', user)).toBe(roll === 'frozen')
    }
  })
})
