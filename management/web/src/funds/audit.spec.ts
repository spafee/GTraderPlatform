import { expect, it } from 'vitest'
import { fundAuditId, fundAuditValue } from './audit'

it('only links a matching successful fund snapshot without rounding long identifiers', () => {
  const target = '9007199254740993'
  const entry = { route: 'POST /api/funds/requests', result: 'success', target, after: { id: target } }
  expect(fundAuditId(entry)).toBe(target)
  expect(fundAuditId({ ...entry, route: entry.route + '/:id/review' })).toBe(target)
  expect(fundAuditId({ ...entry, result: 'rejected' })).toBe('')
  expect(fundAuditId({ ...entry, route: 'POST /api/funds/preview' })).toBe('')
  expect(fundAuditId({ ...entry, target: '9007199254740992' })).toBe('')
  expect(fundAuditId({ ...entry, after: null })).toBe('')
  expect(fundAuditId({ ...entry, target: '0', after: { id: '0' } })).toBe('')
})

it('distinguishes submitted, first-reviewed and posted records without changing source values', () => {
  const snapshot = Object.freeze({ state: 'pending', twoStage: true })
  expect(fundAuditValue(snapshot, 'state')).toBe('待初审')
  expect(fundAuditValue({ ...snapshot, firstReviewer: 'first' }, 'state')).toBe('待终审')
  expect(fundAuditValue({ state: 'pending' }, 'state')).toBe('待复核')
  expect(fundAuditValue({ state: 'rejected' }, 'state')).toBe('已驳回')
  expect(fundAuditValue({ state: 'approved' }, 'state')).toBe('已过账')
  expect(fundAuditValue({ state: 'unknown' }, 'state')).toBe('unknown')
  expect(fundAuditValue({ kind: 'reversal' }, 'kind')).toBe('冲正')
  expect(fundAuditValue({ amount: '0.12345678' }, 'amount')).toBe('0.12345678')
})
