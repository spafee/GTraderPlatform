import { expect, type Page } from '@playwright/test'
export async function login(page: Page, user: 'admin' | 'viewer') {
  await page.goto('/')
  await page.locator('[name="username"]').fill(user)
  await page.locator('[name="password"]').fill('test-only-fixture-' + user)
  await page.getByRole('button', { name: '登录', exact: true }).click()
  await expect(page.getByRole('heading', { name: '系统总览', level: 1 })).toBeVisible()
  await expect(page.getByText('自营一号', { exact: true }).first()).toBeVisible()
}
