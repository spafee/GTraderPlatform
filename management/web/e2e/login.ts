import { expect, type Page, type APIRequestContext } from '@playwright/test'
export async function login(page: Page, user: 'admin' | 'viewer') {
  await page.goto('/')
  await page.locator('[name="username"]').fill(user)
  await page.locator('[name="password"]').fill('test-only-fixture-' + user)
  await page.getByRole('button', { name: '登录', exact: true }).click()
  await expect(page.getByRole('heading', { name: '系统总览', level: 1 })).toBeVisible()
  await expect(page.getByText('自营一号', { exact: true }).first()).toBeVisible()
}

export async function firstLogin(page: Page, username: string, password: string) {
  async function signIn(value: string) {
    await page.locator('[name=username]').fill(username)
    await page.locator('[name=password]').fill(value)
    await page.getByRole('button', { name: '登录', exact: true }).click()
  }
  await signIn(password)
  await expect(page.getByRole('heading', { name: '请修改登录密码' })).toBeVisible()
  await expect(page.locator('#workspace')).toHaveCount(0)
  const changed = password + '-changed'
  await page.locator('[name=currentPassword]').fill(password)
  await page.locator('[name=newPassword]').fill(changed)
  await page.locator('[name=confirmation]').fill(changed)
  await page.getByRole('button', { name: '确认修改' }).click()
  await expect(page.getByText('密码已修改，请使用新密码重新登录')).toBeVisible()
  await signIn(changed)
}

export async function firstLoginApi(
  ctx: APIRequestContext,
  { username, password }: { username: string; password: string },
) {
  const post = async (path: string, data: object) => {
    const response = await ctx.post('/api/' + path, { headers: { 'X-GTrader-Request': '1' }, data })
    expect(response.status(), path).toBe(200)
    return response.json()
  }
  expect((await post('login', { username, password })).mustChangePassword).toBe(true)
  const newPassword = password + '-changed'
  expect((await post('password', { currentPassword: password, newPassword })).ok).toBe(true)
  expect((await post('login', { username, password: newPassword })).mustChangePassword).toBeFalsy()
}
