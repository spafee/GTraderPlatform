import { expect, it } from 'vitest'
import { permitted, managedGroups } from './permissions'
import type { User } from './types'
const operator: User = {
  username: 'ops',
  role: 'operator',
  permissions: ['accounts.read', 'accounts.write', 'audit.read'],
  groups: ['自营交易'],
  accounts: ['8001002'],
  allAccounts: false,
}
it('keeps account grants separate from group management and global audit', () => {
  expect(managedGroups(operator, ['自营交易', '量化策略'])).toEqual(['自营交易'])
  expect(permitted(operator, 'admin')).toBe(false)
  expect(permitted(operator, 'audit.read')).toBe(false)
  expect(permitted(operator, 'accounts.export')).toBe(false)
  expect(permitted({ ...operator, allAccounts: true }, 'audit.read')).toBe(true)
  expect(permitted(null, 'accounts.read')).toBe(false)
  expect(managedGroups({ ...operator, permissions: ['accounts.read'] }, ['自营交易'])).toEqual([])
})
