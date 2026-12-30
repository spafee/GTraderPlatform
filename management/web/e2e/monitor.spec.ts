import { expect, test } from '@playwright/test'
import { login } from './login'

test('monitor keeps management observations, accounts and unsourced gateway status separate', async ({
  page,
}) => {
  await login(page, 'viewer')
  await page.goto('/#/monitor')
  const metrics = page.getByRole('table', { name: '管理与平台监控' })
  await expect(metrics).toContainText('Go 堆对象')
  await expect(metrics.getByRole('row').filter({ hasText: '交易网关' })).toContainText('不可用')
  if (process.env.MANAGER_BROWSER_PROOF === '1') {
    const alarms = page.getByRole('table', { name: '分类告警' })
    const rows = alarms.locator('tbody tr')
    await expect(rows).toHaveCount(10)
    const backlog = rows.filter({ hasText: '异步积压' }).locator('td')
    await expect(backlog.nth(2)).toHaveText(/^\d+$/)
    await expect(backlog.nth(3)).toHaveText(/^\d+$/)
    await expect(backlog.nth(5)).toHaveText(/^\d+ 行$/)
    await expect(rows.filter({ hasText: '监控丢弃' }).locator('td').nth(3)).toHaveText('0')
    if (process.env.MANAGER_CAPTURE === '1')
      await alarms.screenshot({ path: '../evidence/runtime-alarms.png', animations: 'disabled' })
  }
  await page.getByRole('button', { name: '账户连接', exact: true }).click()
  await page.getByLabel('账户编号前缀').fill('8001001')
  await page.getByRole('button', { name: '查询', exact: true }).click()
  const table = page.getByRole('table', { name: '账户连接概况' })
  await expect(table.locator('tbody tr')).toHaveCount(1)
  await expect(table).toContainText('8001001')
  await expect(table).toContainText('不可用')
  await page.getByRole('button', { name: '告警记录', exact: true }).click()
  await page.getByLabel('告警状态').selectOption('open')
  await expect(page.getByRole('table', { name: '告警历史' })).toBeVisible()
  await page.setViewportSize({ width: 390, height: 844 })
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
  await page.getByRole('link', { name: '监控参数', exact: true }).click()
  await expect(page.getByRole('table', { name: '版本对比' })).toBeVisible()
  await expect(page.getByRole('button', { name: '新建版本' })).toHaveCount(0)
})
