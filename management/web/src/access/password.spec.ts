import { afterEach, expect, it, vi } from 'vitest'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import { createPinia } from 'pinia'
import ElementPlus from 'element-plus'
import { useSession } from '../session'
import LoginPage from '../LoginPage.vue'
import PasswordForm from './PasswordForm.vue'
import { passwordError } from './password'

enableAutoUnmount(afterEach)
afterEach(() => vi.unstubAllGlobals())

function fixture(role: 'admin' | 'operator' | 'viewer', mustChangePassword = false) {
  const pinia = createPinia()
  const session = useSession(pinia)
  session.user = {
    role,
    username: role,
    permissions: ['accounts.read'],
    allAccounts: true,
    groups: [],
    accounts: [],
    mustChangePassword,
  }
  return { session, global: { plugins: [pinia, ElementPlus] } }
}

it.each(['admin', 'viewer', 'operator'] as const)(
  'changes %s password and ends the local session',
  async (role) => {
    const fetcher = vi.fn().mockResolvedValueOnce(Response.json({ ok: true }))
    vi.stubGlobal('fetch', fetcher)
    const { session, global } = fixture(role)
    const form = mount(PasswordForm, { global })
    const currentPassword = 'sim-only-123456'
    const newPassword = 'sim-only-987654'
    await form.get('[name=currentPassword]').setValue(currentPassword)
    await form.get('[name=newPassword]').setValue(newPassword)
    await form.get('form').trigger('submit')
    expect(form.text()).toContain('不一致')
    expect(fetcher).not.toHaveBeenCalled()
    await form.get('[name=confirmation]').setValue(newPassword)
    await form.get('form').trigger('submit')
    await flushPromises()
    expect(fetcher).toHaveBeenCalledOnce()
    const [path, init] = fetcher.mock.calls[0]
    expect(path).toBe('/api/password')
    expect(init.method).toBe('POST')
    expect(JSON.parse(init.body)).toEqual({ currentPassword, newPassword })
    expect(session.user).toBeNull()
    expect(session.passwordUpdated).toBe(true)
  },
)

it('limits forced users to password change or logout and clears secrets after rejection', async () => {
  const fetcher = vi
    .fn()
    .mockResolvedValueOnce(Response.json({ error: '当前密码错误' }, { status: 400 }))
    .mockResolvedValueOnce(Response.json({ ok: true }))
  vi.stubGlobal('fetch', fetcher)
  const { session, global } = fixture('admin', true)
  const page = mount(LoginPage, { global })
  expect(page.text()).toContain('请修改登录密码')
  expect(session.admin).toBe(false)
  expect(session.can('accounts.read')).toBe(false)
  await page.get('[name=currentPassword]').setValue('Example-old1234')
  await page.get('[name=newPassword]').setValue('Example-new1234')
  await page.get('[name=confirmation]').setValue('Example-new1234')
  await page.get('form').trigger('submit')
  await flushPromises()
  expect(page.text()).toContain('当前密码错误')
  expect(page.findAll<HTMLInputElement>('input[type=password]').every((i) => !i.element.value)).toBe(
    true,
  )
  expect(page.get('button').text()).toBe('退出登录')
  await page.get('button').trigger('click')
  await flushPromises()
  expect(fetcher.mock.calls[1][0]).toBe('/api/logout')
  expect(session.user).toBeNull()
})

it('validates password length in Unicode characters and bytes', () => {
  for (const value of ['短密码1', 'password only-123', 'passwordonly', '密'.repeat(24) + '1'])
    expect(passwordError(value, value)).not.toBe('')
  const value = '密'.repeat(23) + '123'
  expect(passwordError(value, value)).toBe('')
})
