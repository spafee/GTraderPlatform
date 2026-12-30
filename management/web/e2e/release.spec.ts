import { test, expect, type Page } from '@playwright/test'
import { login, firstLoginApi } from './login'
import { createReleaseUser, releasePost } from './settled'

test('independent release, durable receipt, and USD statement across two browser sessions', async ({
  page,
  browser,
  baseURL,
}) => {
  test.skip(!process.env.MANAGER_TEST_SOURCE, '独立模拟源')
  test.setTimeout(70000)
  const day = '2026-12-24'
  await login(page, 'admin')
  await releasePost(page.request, 'platform/capture', { day, reason: '核对交易日凭证' })
  const credentials = await createReleaseUser(page, 'releasecheck')
  const row = (view: Page) => view.getByRole('row').filter({ hasText: day })
  async function action(view: Page, name: string, state: string) {
    await row(view).getByRole('button', { name, exact: true }).click()
    const dialog = view.getByRole('dialog')
    await dialog.getByRole('textbox').fill('独立离线结算核对' + name)
    await dialog.getByRole('button', { name: '确认' + name }).click()
    await expect(row(view)).toContainText(state)
  }
  await page.goto('/#/settlement')
  await page.locator('#settle-date').fill(day)
  await page.getByRole('link', { name: '平台结算', exact: true }).last().click()
  await expect(row(page)).toContainText('可申请')
  await expect(page.getByText('999,998.98', { exact: true })).toBeVisible()
  await action(page, '申请结算', '待复核')
  await expect(row(page).getByText('通过复核')).toHaveCount(0)
  const reviewer = await browser.newPage({ baseURL, viewport: { width: 390, height: 844 } })
  try {
    await firstLoginApi(reviewer.request, credentials)
    await reviewer.goto('/#/release?day=' + day)
    await action(reviewer, '通过复核', '待提交')
    await expect(row(reviewer).getByText('提交结算')).toHaveCount(0)
    expect(await reviewer.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
  } finally {
    await reviewer.close()
  }
  await page.reload()
  await action(page, '提交结算', '已确认')
  await expect(page.getByText(/独立回执 [1-9]/)).toBeVisible()
  await page.reload()
  await expect(row(page)).toContainText('已确认')
  await expect(row(page).getByText('提交结算')).toHaveCount(0)
  const [download] = await Promise.all([
    page.waitForEvent('download'),
    row(page).getByText('导出结算单').click(),
  ])
  expect(download.suggestedFilename()).toBe('SIMX-' + day + '.csv')
  if (process.env.MANAGER_CAPTURE === '1')
    await page.screenshot({ path: '../evidence/release-confirmed.png', animations: 'disabled' })
})
