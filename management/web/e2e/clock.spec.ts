import { expect, test } from '@playwright/test'
import { login } from './login'

test('手机只读用户核对夜盘和日历空缺，切换市场清除旧结果', async ({ page }) => {
  await page.setViewportSize({ width: 390, height: 844 })
  await login(page, 'viewer')
  await page.getByRole('button', { name: '打开菜单' }).click()
  await page.getByRole('link', { name: '交易日历' }).click()
  const clock = page.getByRole('region', { name: '市场时钟' })
  await expect(clock).toContainText('夜盘 · NIGHT')
  await expect(clock.getByText('2026-12-25', { exact: true })).toBeVisible()
  await expect(clock).toContainText('2026-12-24 21:00 +08:00')
  await clock.locator('#clock-market').fill('CFFEX')
  await page.getByRole('option', { name: /CFFEX/ }).click()
  await expect(clock).toContainText('不在已维护时段内')
  await expect(clock).not.toContainText('夜盘 · NIGHT')
  await clock.locator('#clock-at').fill('2027-05-07T19:20')
  await expect(clock).toContainText('日历未维护')
  await expect(clock).toContainText('2027-05-08 03:20')
  await expect(clock).not.toContainText('2026-12-25')
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
})
