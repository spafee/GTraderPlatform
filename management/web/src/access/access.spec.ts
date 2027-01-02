import { afterEach, expect, it, vi } from 'vitest'
import { DOMWrapper, enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import { createPinia } from 'pinia'
import { useSession } from '../session'
import ElementPlus from 'element-plus'
import AccessDialog from './AccessDialog.vue'
import AccessPage from './AccessPage.vue'
import { sessionSummary, type AccessSnapshot, type Edit } from './model'
import { useAccessDraft } from './useAccessDraft'

enableAutoUnmount(afterEach)
afterEach(() => vi.unstubAllGlobals())
const role = { name: '巡检岗', permissions: ['accounts.read'], version: 3 }
const group = {
  name: '巡检组',
  allAccounts: false,
  role: role.name,
  groups: ['自营交易'],
  accounts: ['8001002'],
  version: 5,
}
const user = { username: 'tester', group: group.name, enabled: true, builtin: false, version: 4 }
const snapshot: AccessSnapshot = {
  permissions: ['accounts.read', 'trades.read', 'audit.read'],
  roles: [role],
  groups: [group],
  users: [{ username: 'admin', group: '', enabled: true, builtin: true, version: 0 }, user],
  sessions: [
    {
      username: 'tester',
      current: false,
      startedAt: '2026-12-20T10:00:00Z',
      expiresAt: '2026-12-20T18:00:00Z',
    },
    {
      username: 'tester',
      current: false,
      startedAt: '2026-12-20T13:00:00Z',
      expiresAt: '2026-12-20T21:00:00Z',
    },
  ],
}
const global = { plugins: [ElementPlus, createPinia()], stubs: { teleport: true } }

async function render(edit: Edit) {
  const component = mount(AccessDialog, {
    props: { edit, snapshot },
    global: { plugins: [ElementPlus] },
  })
  const editor = new DOMWrapper(document.body)
  await flushPromises()
  const button = (name: string) => editor.findAll('button').find((b) => b.text() === name)!
  await editor.get('#access-reason').setValue('模拟操作')
  return { editor, button, component }
}

it('protects built-in users and aggregates all active devices per user', async () => {
  const fetcher = vi.fn().mockResolvedValueOnce(Response.json(snapshot))
  vi.stubGlobal('fetch', fetcher)
  const page = mount(AccessPage, { global })
  await flushPromises()
  expect(page.get('tbody tr').text()).toContain('受保护')
  expect(page.get('tbody tr').findAll('button')).toHaveLength(0)
  expect(sessionSummary(snapshot.sessions)).toEqual([
    { ...snapshot.sessions[1], count: 2, expiresAt: snapshot.sessions[0].expiresAt },
  ])
  await page
    .findAll('nav button')
    .find((b) => b.text() === '在线会话')!
    .trigger('click')
  await page.get('tbody button').trigger('click')
  await flushPromises()
  await page.get('#access-reason').setValue('测试')
  await page.get('form').trigger('submit')
  expect(page.text()).toContain('2 个在线会话')
  expect(fetcher).toHaveBeenCalledOnce()
})

it('validates role dependencies and rejects audit permissions on restricted groups without mutating drafts', async () => {
  const { editor, button } = await render({ kind: 'roles', role })
  await editor.get('input[value="trades.read"]').setValue(true)
  await editor.get('input[value="accounts.read"]').setValue(false)
  await button('核对变更').trigger('click')
  expect(editor.get('[role=alert]').text()).toContain('查询账户')
  await editor.get('input[value="accounts.read"]').setValue(true)
  await editor.get('input[value="audit.read"]').setValue(true)
  await button('核对变更').trigger('click')
  expect(editor.get('[role=alert]').text()).toContain('操作日志')
  await editor.get('input[value="audit.read"]').setValue(false)
  await button('核对变更').trigger('click')
  expect(editor.get('del').text()).toBe('查询账户')
  expect(editor.text()).toContain('涉及 1 位用户')
  expect(role.permissions).toEqual(['accounts.read'])
})

it('switching to full scope clears both selectors on submit and preserves drafts on return', () => {
  const draft = useAccessDraft({ kind: 'groups', group }, snapshot)
  draft.reason.value = '变更范围'
  draft.all.value = true
  expect(draft.validate()).toBe('')
  expect(draft.body()).toEqual({
    ...group,
    reason: '变更范围',
    allAccounts: true,
    groups: [],
    accounts: [],
  })
  draft.all.value = false
  expect(draft.validate()).toContain('没有需要保存的变更')
  expect(draft.body()).toEqual({ ...group, reason: '变更范围' })
})

it('reviews a password reset without displaying secrets and blocks retry after stale writes', async () => {
  const fetcher = vi.fn().mockResolvedValueOnce(Response.json({ error: '版本过期' }, { status: 409 }))
  vi.stubGlobal('fetch', fetcher)
  const { editor, button, component } = await render({ kind: 'users', user, action: 'reset-password' })
  const password = 'simulation-only1'
  await editor.get('#access-password').setValue(password)
  await button('核对变更').trigger('click')
  expect(editor.get('[role=alert]').text()).toContain('不一致')
  await editor.get('#access-confirm').setValue(password)
  await button('核对变更').trigger('click')
  expect(editor.html()).not.toContain(password)
  expect(fetcher).not.toHaveBeenCalled()
  const save = button('确认重置')
  await Promise.all([save.trigger('click'), save.trigger('click')])
  await flushPromises()
  expect(fetcher).toHaveBeenCalledOnce()
  const [path, init] = fetcher.mock.calls[0]
  expect(path).toBe('/api/access/reset-password')
  expect(init.method).toBe('POST')
  expect(JSON.parse(init.body)).toEqual({
    username: 'tester',
    version: 4,
    newPassword: password,
    reason: '模拟操作',
  })
  expect(editor.text()).toContain('版本过期')
  expect(editor.text()).not.toContain('确认重置')
  expect(component.emitted('saved')).toBeUndefined()
})

it('sends an explicit versioned disable without the password or built-in flags', async () => {
  const fetcher = vi.fn().mockResolvedValueOnce(Response.json({ ok: true }))
  vi.stubGlobal('fetch', fetcher)
  const { button, component } = await render({ kind: 'users', user, action: 'toggle' })
  await button('核对变更').trigger('click')
  expect(fetcher).not.toHaveBeenCalled()
  await button('确认禁用').trigger('click')
  await flushPromises()
  expect(JSON.parse(fetcher.mock.calls[0][1].body)).toEqual({
    username: 'tester',
    group: group.name,
    version: 4,
    enabled: false,
    reason: '模拟操作',
  })
  expect(component.emitted('saved')).toEqual([['tester', false]])
})

it('lists account logins separately and only exposes lock and reset on scoped or built-in viewer rows', async () => {
  const users = [
    { ...user, username: 'viewer', builtin: true, group: '' },
    {
      ...user,
      username: 'single',
      accountId: '8091',
      group: '',
      mustChangePassword: true,
      failedAttempts: 5,
      lockedUntil: '2026-12-30T02:00:00Z',
    },
  ]
  vi.stubGlobal('fetch', vi.fn().mockResolvedValueOnce(Response.json({ ...snapshot, users })))
  const page = mount(AccessPage, { global })
  await flushPromises()
  const rows = page.findAll('tbody tr')
  expect(rows[0].findAll('button').map((b) => b.text())).toEqual(['重置密码', '锁定'])
  expect(rows[1].findAll('button').map((b) => b.text())).toEqual(['重置密码', '解锁'])
  expect(rows[1].text()).toContain('待改密')
  expect(rows[1].text()).toContain('临时锁定')
  await page.get('input').setValue('8091')
  expect(page.findAll('tbody tr')).toHaveLength(1)
  expect(page.get('tbody').text()).toContain('single')
})

it.each(['lock', 'unlock'] as const)(
  'sends only the versioned %s request after confirmation',
  async (action) => {
    const fetcher = vi.fn().mockResolvedValueOnce(Response.json({ ok: true }))
    vi.stubGlobal('fetch', fetcher)
    const { button, editor } = await render({
      kind: 'users',
      user: { ...user, locked: action === 'unlock' },
      action,
    })
    expect(editor.find('input[type=password]').exists()).toBe(false)
    await button('核对变更').trigger('click')
    expect(fetcher).not.toHaveBeenCalled()
    await button(action === 'lock' ? '确认锁定' : '确认解锁').trigger('click')
    await flushPromises()
    const [path, init] = fetcher.mock.calls[0]
    expect(path).toBe('/api/access/lock')
    expect(init.method).toBe('POST')
    expect(JSON.parse(init.body)).toEqual({
      username: 'tester',
      version: 4,
      reason: '模拟操作',
      locked: action === 'lock',
    })
  },
)

it('requires a single account and keeps initial passwords out of preview and reason', () => {
  const draft = useAccessDraft(
    { kind: 'users', action: 'account-login' },
    { ...snapshot, currentRun: 'batch-21', roles: [], groups: [] },
  )
  draft.name.value = 'account_user'
  draft.password.value = draft.confirmPassword.value = 'Example-1234567'
  draft.reason.value = draft.password.value
  expect(draft.validate()).toContain('请选择交易账户')
  draft.accountId.value = '8001001'
  expect(draft.validate()).toContain('请勿')
  draft.reason.value = '关联交易账户'
  expect(draft.validate()).toBe('')
  expect(JSON.stringify(draft.summary.value)).not.toContain(draft.password.value)
  expect(draft.body()).toEqual({
    accountId: '8001001',
    accountRun: 'batch-21',
    username: 'account_user',
    password: draft.password.value,
    reason: '关联交易账户',
  })
})

it.each([0, 1])('uses only runtime IDs for an account picker with %i results', async (total) => {
  const fetcher = vi
    .fn()
    .mockResolvedValueOnce(
      Response.json({ items: total ? [{ id: '8001001', name: '演练' }] : [], total }),
    )
  vi.stubGlobal('fetch', fetcher)
  mount(AccessDialog, {
    props: { edit: { kind: 'users', action: 'account-login' }, runtime: true, snapshot },
    global: { plugins: [ElementPlus] },
  })
  await flushPromises()
  expect(fetcher).toHaveBeenCalledOnce()
  expect(fetcher.mock.calls[0][0]).toBe('/api/run/accounts?q=')
})

it('limits runtime access administration to platform logins and sessions and shows the bound run', async () => {
  const pinia = createPinia()
  useSession(pinia).user = {
    username: 'admin',
    role: 'admin',
    allAccounts: true,
    permissions: [],
    groups: [],
    accounts: [],
    dataProfile: 'runtime',
  }
  const users = [{ ...user, group: '', accountId: '8001001', accountRun: 'batch-21' }]
  vi.stubGlobal(
    'fetch',
    vi.fn().mockResolvedValueOnce(Response.json({ ...snapshot, users, currentRun: 'batch-22' })),
  )
  const page = mount(AccessPage, { global: { plugins: [ElementPlus, pinia] } })
  await flushPromises()
  expect(page.findAll('nav button').map((b) => b.text())).toEqual(['用户', '在线会话'])
  expect(page.text()).toContain('新增交易账户登录名')
  expect(page.text()).not.toContain('新增用户')
  expect(page.text()).toContain('batch-21')
  expect(page.text()).toContain('batch-22')
  expect(page.text()).toContain('非当前批次，无法登录')
  expect(page.findAll('tbody button').map((b) => b.text())).toEqual(['重置密码', '锁定'])
})

it('keeps market drafts separate from account grants and requires explicit full market selection', () => {
  const draft = useAccessDraft(
    { kind: 'groups', group: { ...group, parameterMarkets: ['CFFEX'] } },
    snapshot,
  )
  draft.reason.value = '核对市场范围'
  draft.limitMarkets.value = false
  expect(draft.validate()).toBe('')
  expect(draft.body()).toMatchObject({ parameterMarkets: [], accounts: group.accounts })
  draft.limitMarkets.value = true
  expect(draft.validate()).toContain('没有需要保存')
  draft.selectedMarkets.value = []
  expect(draft.validate()).toContain('至少选择一个参数市场')
  draft.selectedMarkets.value = ['SHFE']
  expect(draft.body()).toMatchObject({ parameterMarkets: ['SHFE'] })
})
