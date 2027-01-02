import { expect, test } from '@playwright/test'
import { login } from './login'

test('按品种缩短夜盘，时钟按所属交易日收窄并可切回市场', async ({ page }) => {
  await login(page, 'admin')
  await page.getByRole('link', { name: '交易日历' }).click()
  const clock = page.getByRole('region', { name: '市场时钟' })
  await expect(clock).toContainText('夜盘 · NIGHT')
  await page.getByRole('button', { name: '品种时段', exact: true }).click()
  await page.getByRole('button', { name: '新增品种时段' }).click()
  for (const [id, code] of [
    ['market', 'SHFE'],
    ['product', 'AG'],
  ]) {
    await page.locator('#ops-' + id).fill(code)
    await page.getByRole('option', { name: new RegExp('^' + code + '( · |$)') }).click()
  }
  await page.locator('#ops-day').fill('2026-12-25')
  await page.locator('#ops-slot').fill('NIGHT')
  await page.locator('.el-select:has(#ops-arrangement)').click()
  await page.getByRole('option', { name: '指定时段' }).click()
  await page.locator('#ops-openat').fill('2026-12-24T22:00')
  await page.locator('#ops-closeat').fill('2026-12-25T01:00')
  await page.locator('#ops-reason').fill('缩短模拟夜盘')
  await page.getByRole('button', { name: '核对变更' }).click()
  await page.getByRole('button', { name: '确认保存' }).click()
  await expect(page.getByRole('dialog')).toBeHidden()
  await clock.getByLabel('时钟品种').fill('AG')
  await expect(clock).toContainText('不在品种交易时段内')
  await clock.locator('#clock-at').fill('2026-12-24T14:00')
  await expect(clock).toContainText('夜盘 · NIGHT')
  await expect(clock).toContainText('AG · 2026-12-24 22:00')
  await clock.locator('#clock-at').fill('2026-12-24T17:00')
  await expect(clock).toContainText('不在品种交易时段内')
  await clock.getByLabel('时钟品种').fill('')
  await expect(clock).toContainText('夜盘 · NIGHT')
})
