import { computed, shallowRef } from 'vue'
import {
  affectedUsers,
  categories,
  permissionError,
  roleSummary,
  sameItems,
  scopeSummary,
  type AccessSnapshot,
  type Edit,
  type AccessGroup,
} from './model'

export function useAccessDraft(edit: Edit, snapshot: AccessSnapshot) {
  const user = edit.kind === 'users' ? edit.user : undefined
  const group = edit.kind === 'groups' ? edit.group : undefined
  const role = edit.kind === 'roles' ? edit.role : undefined
  const toggle = edit.kind === 'users' && edit.toggle
  const revoke = edit.kind === 'sessions'
  const create = !revoke && !user && !group && !role
  const version = user?.version ?? group?.version ?? role?.version ?? 0
  const title = revoke
    ? '强制下线'
    : toggle
      ? user?.enabled
        ? '禁用用户'
        : '启用用户'
      : (create ? '新增' : '编辑') + categories[edit.kind]
  const confirmLabel = revoke
    ? '确认下线'
    : toggle
      ? user?.enabled
        ? '确认禁用'
        : '确认启用'
      : '确认保存'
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
  const scope = computed<AccessGroup>(() => ({
    name: name.value.trim(),
    role: roleName.value,
    version,
    allAccounts: all.value,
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
      if (user?.builtin) return '系统内置用户不可编辑'
      if (!/^[a-z][a-z0-9_]{2,31}$/.test(name.value))
        return '登录名以小写字母开头，仅支持小写字母、数字和下划线，共 3–32 位'
      if (!selectedGroup.value || !selectedRole.value) return '请选择有效用户组'
      if (create || password.value || confirmPassword.value) {
        const bytes = new TextEncoder().encode(password.value).length
        if (
          Array.from(password.value).length < 12 ||
          bytes > 72 ||
          !/\p{L}/u.test(password.value) ||
          !/\p{Nd}/u.test(password.value) ||
          /[\s\p{Cc}]/u.test(password.value)
        )
          return '密码至少 12 个字符且不超过 72 字节，须含字母和数字，不含空白或控制字符'
        if (password.value !== confirmPassword.value) return '两次输入的密码不一致'
      }
      if (!toggle && groupName.value === user?.group && !password.value) return '没有需要保存的变更'
    }
    if (edit.kind === 'roles') {
      const error = permissionError(
        permissions.value,
        snapshot.groups.some((g) => g.role === role?.name && !g.allAccounts),
      )
      if (error) return error
      if (role && sameItems(permissions.value, role.permissions)) return '没有需要保存的变更'
    }
    if (edit.kind === 'groups') {
      const scopeValue = scope.value
      if (!selectedRole.value) return '请选择有效角色'
      const error = permissionError(selectedRole.value.permissions, !all.value)
      if (error) return error
      if (!all.value && !scopeValue.groups.length && !scopeValue.accounts.length)
        return '请至少选择一个账户组或独立账户'
      if (
        group &&
        roleName.value === group.role &&
        all.value === group.allAccounts &&
        sameItems(group.groups, scopeValue.groups) &&
        sameItems(group.accounts, scopeValue.accounts)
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
    if (version) add('当前版本', 'v' + version)
    if (edit.kind === 'users') {
      add('用户组', groupName.value, user?.group)
      add('用户状态', enabled ? '正常' : '已禁用', user ? (user.enabled ? '正常' : '已禁用') : undefined)
      if (password.value) add('密码', create ? '设置初始密码' : '重置密码')
    }
    if (edit.kind === 'groups' || edit.kind === 'users') {
      const previous = group ?? snapshot.groups.find((g) => g.name === user?.group)
      add('角色', selectedGroup.value?.role ?? '不可用', previous?.role)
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
        return {
          ...common,
          username: name.value,
          group: groupName.value,
          enabled,
          ...(password.value ? { password: password.value } : {}),
        }
      case 'groups':
        return { ...common, ...scope.value }
      case 'roles':
        return { ...common, name: name.value, permissions: permissions.value }
    }
  }
  return {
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
