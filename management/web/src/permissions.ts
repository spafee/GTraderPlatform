import type { User } from './types'

// Menu visibility is a convenience. The Go service also enforces each right
// and applies the data scope before counting, grouping, or exporting records.
export function permitted(user: User | null, permission: string): boolean {
  if (!user || user.mustChangePassword) return false
  if (user.role === 'admin') return true
  if (permission === 'admin') return false
  if (['audit.read', 'monitor.read', 'platform.run'].includes(permission) && !user.allAccounts)
    return false
  return user.permissions.includes(permission)
}

export function managedGroups(user: User | null, all: readonly string[]) {
  if (!permitted(user, 'accounts.write') || !user) return []
  return user.allAccounts ? [...all] : all.filter((group) => user.groups.includes(group))
}
