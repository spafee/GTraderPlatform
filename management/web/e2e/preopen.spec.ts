import { test, expect } from '@playwright/test'
import { fillPreopen } from './preopen-form'
import { login } from './login'

test('preopen checks the explicit scenario, never reuses old results and links the prior settlement', async ({
  page,
}) => {
  await login(page, 'admin')
  await page.getByRole('link', { name: '开盘前检查' }).click()
  const input = await fillPreopen(page)
  const button = page.getByRole('button', { name: '开始检查' })
  const table = page.getByRole('table', { name: '开盘前检查结果' })
  await button.click()
  await expect(table).toContainText('指定账户不存在或不可见')
  let requests = 0
  await page.route('**/api/mandates/preopen', async (route) => {
    requests++
    expect(route.request().postDataJSON()).toEqual(input)
    await route.fulfill({
      json: {
        scenario: input,
        checked: '2026-12-24T10:00:00Z',
        previous: '2026-12-24',
        items: [
          { item: '上日结算', state: 'ok', detail: '第 3 版' },
          { item: '柜台连接', state: 'review', detail: '需另行核对' },
          { item: '授权回执', state: 'blocked', detail: '未接收' },
        ],
      },
    })
  })
  await button.click()
  await expect(table.getByRole('link', { name: '上日结算' })).toHaveAttribute('href', /day=2026-12-24/)
  await page.getByText('只看异常和待核对', { exact: true }).click()
  await expect(table).not.toContainText('第 3 版')
  await expect(table).toContainText('需另行核对')
  await expect(table).toContainText('未接收')
  await page.setViewportSize({ width: 390, height: 844 })
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
  await page.getByLabel('试算价格').fill('4010')
  await expect(table).toHaveCount(0)
  expect(requests).toBe(1)
})
test('viewer has no opening checks entry', async ({ page }) => {
  await login(page, 'viewer')
  await expect(page.getByRole('link', { name: '开盘前检查' })).toHaveCount(0)
})

for (const [item, category] of [
  ['品种规格', '品种规格'],
  ['最后交易日', '合约'],
  ['合约', '合约'],
  ['结算汇率', '汇率'],
]) {
  test(`preopen opens the correct reference category for ${item}`, async ({ page }) => {
    await login(page, 'admin')
    await page.getByRole('link', { name: '开盘前检查' }).click()
    const scenario = await fillPreopen(page)
    await page.route('**/api/mandates/preopen', (route) =>
      route.fulfill({
        json: {
          scenario,
          checked: '2026-12-24T10:00:00Z',
          items: [{ item, state: 'review', detail: '请核对' }],
        },
      }),
    )
    await page.getByRole('button', { name: '开始检查' }).click()
    if (item === '结算汇率' || item === '最后交易日')
      await page.setViewportSize({ width: 390, height: 844 })
    const table = page.getByRole('table', { name: '开盘前检查结果' })
    await table.getByRole('link', { name: item, exact: true }).click()
    const nav = page.getByRole('navigation', { name: '基础数据分类' })
    await expect(nav.getByRole('button', { name: category, exact: true })).toHaveAttribute(
      'aria-pressed',
      'true',
    )
    await expect(page.getByRole('table', { name: category, exact: true })).toBeVisible()
  })
}
