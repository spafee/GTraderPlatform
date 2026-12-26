import { describe, expect, it } from 'vitest'
import {
  allowed,
  canReview,
  display,
  draftOf,
  sameScope,
  validate,
  type Run,
  type Version,
} from './schedule'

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
  const run = {
    plan: draftOf(),
    steps: { cutoff: 'done', roll: 'waiting', settle: 'done', publish: 'waiting' },
    proposer: 'maker',
    settler: 'operator',
    evidence: 'lots=1',
    reviewer: '',
  } as Run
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
