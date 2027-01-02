import { expect, test } from '@playwright/test'
import { login } from './login'

test('动态口令申请须核对密码，关闭待确认窗口后仍可正常登录', async ({ page }) => {
  await login(page, 'viewer')
  const open = async () => {
    await page.getByRole('button', { name: '修改密码', exact: true }).click()
    await page.getByRole('button', { name: '设置动态口令' }).click()
  }
  await open()
  const dialog = page.getByRole('dialog')
  await expect(dialog).toContainText('未启用')
  await dialog.locator('[name=factorPassword]').fill('test-only-fixture-viewer')
  await dialog.getByRole('button', { name: '获取绑定密钥' }).click()
  await expect(dialog.locator('code')).toHaveCount(1)
  await expect(dialog.getByRole('button', { name: '确认启用' })).toBeDisabled()
  await dialog.getByRole('button', { name: '返回' }).click()
  await expect(dialog.locator('code')).toHaveCount(0)
  await dialog.getByRole('button', { name: '取消' }).click()
  await page.getByRole('button', { name: '退出登录' }).click()
  await expect(page.locator('[name=code]')).toBeVisible()
  await login(page, 'viewer')
  await open()
  await expect(dialog).toContainText('未启用')
  await expect(dialog.locator('code')).toHaveCount(0)
})
