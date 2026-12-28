import { expect, test, type Page } from '@playwright/test'
import { login } from './login'

async function confirmChange(page: Page, reason: string, action = '确认保存') {
  const dialog = page.getByRole('dialog')
  await dialog.locator('#access-reason').fill(reason)
  await dialog.getByRole('button', { name: '核对变更' }).click()
  await expect(dialog.getByText(reason, { exact: true })).toBeVisible()
  await dialog.getByRole('button', { name: action }).click()
  await expect(dialog).toBeHidden()
}

test('role and group restrict the new operator, revoke ends the session and disable persists', async ({
  page,
  browser,
}) => {
  const suffix = Date.now()
  const role = '核对岗' + suffix,
    group = '交易组' + suffix,
    username = 'op_' + suffix,
    password = 'sim-role1-' + suffix
  await login(page, 'admin')
  const menu = page.getByRole('button', { name: '打开菜单' })
  if (await menu.isVisible()) await menu.click()
  await page.getByRole('link', { name: '用户与权限', exact: true }).click()
  const tab = (name: string) =>
    page.getByRole('navigation', { name: '权限分类' }).getByRole('button', { name, exact: true }).click()
  const row = (name: string) => page.getByRole('row').filter({ hasText: name })
  await tab('角色')
  await page.getByRole('button', { name: '新增角色' }).click()
  await page.locator('#access-name').fill(role)
  await page.getByRole('checkbox', { name: '查询账户' }).check()
  await confirmChange(page, '建立核对岗')
  await expect(row(role)).toContainText('查询账户')

  await tab('用户组')
  await page.getByRole('button', { name: '新增用户组' }).click()
  await page.locator('#access-name').fill(group)
  await page.locator('#access-role').fill(role)
  await page.getByRole('option', { name: role }).click()
  await page.locator('#access-accounts').fill('8001001')
  await page.getByRole('option', { name: /8001001 · 自营一号/ }).click()
  await confirmChange(page, '授予单一账户')
  await expect(row(group)).toContainText('8001001')

  await tab('用户')
  await page.getByRole('button', { name: '新增用户', exact: true }).click()
  await page.locator('#access-name').fill(username)
  await page.locator('#access-group').fill(group)
  await page.getByRole('option', { name: group }).click()
  await page.locator('#access-password').fill(password)
  await page.locator('#access-confirm').fill(password)
  await confirmChange(page, '建立模拟操作员')
  await expect(row(username)).toContainText('正常')

  const operator = await browser.newPage()
  try {
    await operator.goto(new URL('/', page.url()).href)
    await operator.locator('[name="username"]').fill(username)
    await operator.locator('[name="password"]').fill(password)
    await operator.getByRole('button', { name: '登录', exact: true }).click()
    await expect(operator.getByText('自营一号', { exact: true }).first()).toBeVisible()
    await expect(operator.getByText('量化趋势 A', { exact: true })).toHaveCount(0)
    await expect(operator.getByRole('link', { name: '用户与权限' })).toHaveCount(0)
    await tab('在线会话')
    await page.getByRole('button', { name: '刷新权限资料' }).click()
    await row(username).getByRole('button', { name: '强制下线' }).click()
    await confirmChange(page, '离线会话演练', '确认下线')
    await expect(page.getByText('当前登录', { exact: true })).toBeVisible()
    await expect(row(username)).toHaveCount(0)
    await operator.reload()
    await expect(operator.getByRole('button', { name: '登录', exact: true })).toBeVisible()
  } finally {
    await operator.close()
  }
  await tab('用户')
  await page.getByRole('textbox', { name: '筛选权限资料' }).fill(username)
  await row(username).getByRole('button', { name: '禁用' }).click()
  await confirmChange(page, '关闭模拟操作员', '确认禁用')
  await expect(row(username)).toContainText('已禁用')
  await page.reload()
  await page.getByRole('textbox', { name: '筛选权限资料' }).fill(username)
  await expect(row(username)).toContainText('已禁用')
})
