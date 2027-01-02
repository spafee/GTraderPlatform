import { passwordError } from './password'
import { computed, shallowRef } from 'vue'
import {
  affectedUsers,
  categories,
  permissionError,
  roleSummary,
  sameItems,
  scopeSummary,
  parameterSummary,
  type AccessSnapshot,
  type Edit,
  type AccessGroup,
} from './model'

export function useAccessDraft(edit: Edit, snapshot: AccessSnapshot) {
  const user = edit.kind === 'users' ? edit.user : undefined
  const group = edit.kind === 'groups' ? edit.group : undefined
  const role = edit.kind === 'roles' ? edit.role : undefined
  const action = edit.kind === 'users' ? edit.action : undefined
  const assigning = action === 'department'
  const department = shallowRef(user?.department ?? '')
  const departments = [...new Set(snapshot.users.map((u) => u.department ?? '').filter(Boolean))].sort(
    (a, b) => a.localeCompare(b, 'zh'),
  )
  const toggle = action === 'toggle'
  const reset = action === 'reset-password'
  const lock = action === 'lock' || action === 'unlock'
  const accountLogin = action === 'account-login'
  const accountId = shallowRef(user?.accountId ?? '')
  const endpoint = action === 'unlock' ? 'lock' : action && !toggle ? action : edit.kind
  const revoke = edit.kind === 'sessions'
  const create = !revoke && !user && !group && !role
  const version = assigning
    ? user?.departmentVersion
    : (user?.version ?? group?.version ?? role?.version ?? 0)
  function labels() {
    if (revoke) return ['强制下线', '确认下线']
    switch (action) {
      case 'department':
        return ['调整部门', '确认保存']
      case 'account-login':
        return ['新增交易账户登录名', '确认保存']
      case 'reset-password':
        return ['重置密码', '确认重置']
      case 'lock':
        return ['锁定登录', '确认锁定']
      case 'unlock':
        return ['解锁登录', '确认解锁']
      case 'toggle':
        return user?.enabled ? ['禁用用户', '确认禁用'] : ['启用用户', '确认启用']
      default:
        return [(create ? '新增' : '编辑') + categories[edit.kind], '确认保存']
    }
  }
  const [title, confirmLabel] = labels()
  const name = shallowRef(revoke ? edit.username : (user?.username ?? role?.name ?? group?.name ?? ''))
  const enabled = toggle ? !user?.enabled : (user?.enabled ?? true)
  const password = shallowRef('')
  const confirmPassword = shallowRef('')
  const reason = shallowRef('')
  const roleName = shallowRef(group?.role ?? '')
  const groupName = shallowRef(user?.group ?? '')
  const permissions = shallowRef([...(role?.permissions ?? [])])
  const all = shallowRef(group?.allAccounts ?? false)
  const accountGroups = shallowRef([...(group?.groups ?? [])])
  const accounts = shallowRef([...(group?.accounts ?? [])])
  const selectedMarkets = shallowRef([...(group?.parameterMarkets ?? [])])
  const limitMarkets = shallowRef(selectedMarkets.value.length > 0)
  const scope = computed<AccessGroup>(() => ({
    name: name.value.trim(),
    role: roleName.value,
    version: group?.version ?? 0,
    allAccounts: all.value,
    ...(limitMarkets.value || group?.parameterMarkets?.length
      ? { parameterMarkets: limitMarkets.value ? selectedMarkets.value : [] }
      : {}),
    groups: all.value ? [] : accountGroups.value,
    accounts: all.value ? [] : accounts.value,
  }))
  const selectedGroup = computed(() =>
    edit.kind === 'groups' ? scope.value : snapshot.groups.find((g) => g.name === groupName.value),
  )
  const selectedRole = computed(() => snapshot.roles.find((r) => r.name === selectedGroup.value?.role))
  const affected = affectedUsers(edit, snapshot)
  const affectedSessions = snapshot.sessions.filter((s) => affected.has(s.username)).length

  function validate() {
    name.value = name.value.trim()
    reason.value = reason.value.trim()
    if (!name.value)
      return edit.kind === 'users' ? '请填写登录名' : '请填写' + categories[edit.kind] + '名称'
    if (create && ['admin', 'viewer', 'operator'].includes(name.value)) return '系统保留名称不可使用'
    if (edit.kind === 'users') {
      if (create && !/^[a-z][a-z0-9_]{2,31}$/.test(name.value))
        return '登录名以小写字母开头，仅支持小写字母、数字和下划线，共 3–32 位'
      if (accountLogin && !accountId.value) return '请选择交易账户'
      if (assigning) {
        department.value = department.value.trim()
        if (!user?.group || user.builtin || user.accountId || version === undefined)
          return '请刷新用户资料'
        if ([...department.value].length > 40) return '部门名称限 40 字'
        if (department.value === (user.department ?? '')) return '没有需要保存的变更'
      }
      if (!assigning && !accountLogin && !reset && !lock) {
        if (user?.builtin || user?.accountId) return '此用户不可编辑'
        if (!selectedGroup.value || !selectedRole.value) return '请选择有效用户组'
        if (!toggle && groupName.value === user?.group) return '没有需要保存的变更'
      }
      if (create || reset) {
        const error = passwordError(password.value, confirmPassword.value)
        if (error) return error
        if (reason.value.includes(password.value)) return '请勿在操作原因中填写密码'
      }
    }
    if (edit.kind === 'roles') {
      const error = permissionError(
        permissions.value,
        snapshot.groups.some(
          (g) => g.role === role?.name && (!g.allAccounts || !!g.parameterMarkets?.length),
        ),
      )
      if (error) return error
      if (role && sameItems(permissions.value, role.permissions)) return '没有需要保存的变更'
    }
    if (edit.kind === 'groups') {
      const scopeValue = scope.value
      if (!selectedRole.value) return '请选择有效角色'
      if (limitMarkets.value && !selectedMarkets.value.length) return '请至少选择一个参数市场'
      const error = permissionError(selectedRole.value.permissions, !all.value || limitMarkets.value)
      if (error) return error
      if (!all.value && !scopeValue.groups.length && !scopeValue.accounts.length)
        return '请至少选择一个账户组或独立账户'
      if (
        group &&
        roleName.value === group.role &&
        all.value === group.allAccounts &&
        sameItems(group.groups, scopeValue.groups) &&
        sameItems(group.accounts, scopeValue.accounts) &&
        sameItems(group.parameterMarkets ?? [], scopeValue.parameterMarkets ?? [])
      )
        return '没有需要保存的变更'
    }
    if (!reason.value) return '请填写操作原因'
    return ''
  }

  const summary = computed(() => {
    const rows: { label: string; value: string; before?: string }[] = []
    function add(label: string, value: string, before?: string) {
      rows.push({ label, value, before: before === value ? undefined : before })
    }
    add(edit.kind === 'users' || revoke ? '登录名' : categories[edit.kind] + '名称', name.value)
    if (assigning) {
      add('部门版本', 'v' + version)
      add('部门', department.value || '未分配', user?.department || '未分配')
      add('操作原因', reason.value)
      return rows
    }
    if (version) add('当前版本', 'v' + version)
    if (accountId.value) add('交易账户', accountId.value)
    if (user?.accountRun) add('运行批次', user.accountRun)
    if (accountLogin && snapshot.currentRun) add('运行批次', snapshot.currentRun)
    if (accountLogin) add('功能权限', '仅查询该账户的账户、交易和资金资料')
    if (edit.kind === 'users' && (create || reset)) add('平台密码', '下次登录必须修改')
    if (lock) add('登录限制', action === 'lock' ? '禁止登录' : '解除锁定并清除失败次数')
    if (reset || lock || accountLogin) {
      add('操作原因', reason.value)
      return rows
    }
    if (edit.kind === 'users') {
      add('用户组', groupName.value, user?.group)
      add('用户状态', enabled ? '正常' : '已禁用', user ? (user.enabled ? '正常' : '已禁用') : undefined)
    }
    if (edit.kind === 'groups' || edit.kind === 'users') {
      const previous = group ?? snapshot.groups.find((g) => g.name === user?.group)
      add('角色', selectedGroup.value?.role ?? '不可用', previous?.role)
      add('市场参数范围', parameterSummary(selectedGroup.value), previous && parameterSummary(previous))
      add('交易账户范围', scopeSummary(selectedGroup.value), previous && scopeSummary(previous))
    }
    if (!revoke) {
      const before =
        role ??
        snapshot.roles.find(
          (r) => r.name === (group?.role ?? snapshot.groups.find((g) => g.name === user?.group)?.role),
        )
      add(
        '功能权限',
        roleSummary(edit.kind === 'roles' ? permissions.value : (selectedRole.value?.permissions ?? [])),
        before && roleSummary(before.permissions),
      )
    }
    add('操作原因', reason.value)
    return rows
  })

  function body() {
    const common = { version, reason: reason.value }
    switch (edit.kind) {
      case 'sessions':
        return { username: edit.username, reason: reason.value }
      case 'users':
        if (assigning) return { ...common, username: name.value, department: department.value }
        if (accountLogin)
          return {
            accountId: accountId.value,
            ...(snapshot.currentRun ? { accountRun: snapshot.currentRun } : {}),
            username: name.value,
            password: password.value,
            reason: reason.value,
          }
        if (reset) return { ...common, username: name.value, newPassword: password.value }
        if (lock) return { ...common, username: name.value, locked: action === 'lock' }
        return {
          ...common,
          username: name.value,
          group: groupName.value,
          enabled,
          ...(create ? { password: password.value } : {}),
        }
      case 'groups':
        return { ...common, ...scope.value }
      case 'roles':
        return { ...common, name: name.value, permissions: permissions.value }
    }
  }
  return {
    endpoint,
    assigning,
    department,
    departments,
    action,
    reset,
    accountLogin,
    accountId,
    lock,
    title,
    confirmLabel,
    toggle,
    revoke,
    create,
    enabled,
    name,
    password,
    confirmPassword,
    roleName,
    groupName,
    permissions,
    all,
    accountGroups,
    limitMarkets,
    selectedMarkets,
    accounts,
    reason,
    affected,
    affectedSessions,
    summary,
    selectedGroup,
    selectedRole,
    validate,
    body,
  }
}
