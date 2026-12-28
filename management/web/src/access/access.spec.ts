import { afterEach, expect, it, vi } from 'vitest'
import { DOMWrapper, enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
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
const global = { plugins: [ElementPlus], stubs: { teleport: true } }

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
  const { editor, button, component } = await render({ kind: 'users', user })
  const password = 'simulation-only1'
  await editor.get('#access-password').setValue(password)
  await button('核对变更').trigger('click')
  expect(editor.get('[role=alert]').text()).toContain('不一致')
  await editor.get('#access-confirm').setValue(password)
  await button('核对变更').trigger('click')
  expect(editor.html()).not.toContain(password)
  expect(fetcher).not.toHaveBeenCalled()
  const save = button('确认保存')
  await Promise.all([save.trigger('click'), save.trigger('click')])
  await flushPromises()
  expect(fetcher).toHaveBeenCalledOnce()
  const [path, init] = fetcher.mock.calls[0]
  expect(path).toBe('/api/access/users')
  expect(init.method).toBe('PUT')
  expect(JSON.parse(init.body)).toEqual({
    username: 'tester',
    group: group.name,
    version: 4,
    enabled: true,
    password,
    reason: '模拟操作',
  })
  expect(editor.text()).toContain('版本过期')
  expect(editor.text()).not.toContain('确认保存')
  expect(component.emitted('saved')).toBeUndefined()
})

it('sends an explicit versioned disable without the password or built-in flags', async () => {
  const fetcher = vi.fn().mockResolvedValueOnce(Response.json({ ok: true }))
  vi.stubGlobal('fetch', fetcher)
  const { button, component } = await render({ kind: 'users', user, toggle: true })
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
