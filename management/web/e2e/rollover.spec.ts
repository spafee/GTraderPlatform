import { expect, test } from '@playwright/test'
import { login } from './login'
import { createReleaseUser, releasePost, seedSettlement } from './settled'

test('rollover validates the independent statement, keeps business day and carries the opening once', async ({
  page,
  browser,
  baseURL,
}) => {
  test.skip(!process.env.MANAGER_TEST_SOURCE, '需独立模拟平台')
  test.setTimeout(80000)
  await login(page, 'admin')
  await seedSettlement(page)
  const credentials = await createReleaseUser(page, 'rolldatecheck')
  await page.goto('/#/rollover')
  const market = page.getByLabel('交易市场', { exact: true })
  await market.selectOption('sample:CFFEX')
  await expect(page.getByText('管理样本缺少独立平台核账与共享截止', { exact: false })).toBeVisible()
  await market.selectOption('SIMX')
  await expect(page.getByRole('table', { name: '切换检查' })).toContainText('已逐笔核对')
  await page.getByRole('button', { name: '申请切换' }).click()
  const dialog = page.getByRole('dialog')
  await expect(dialog).toContainText('999,998.98')
  await dialog.getByLabel('申请原因').fill('独立日历核对')
  await dialog.getByRole('button', { name: '核对申请' }).click()
  await dialog.getByRole('button', { name: '确认提交' }).click()
  const history = page.getByRole('table', { name: '交易日切换记录' })
  await expect(history).toContainText('待复核')
  await history.getByRole('button', { name: '详情' }).click()
  await expect(dialog).toContainText('不能复核本人的申请')
  await dialog.getByRole('button', { name: '关闭', exact: true }).click()
  const reviewer = await browser.newPage({ baseURL })
  try {
    await releasePost(reviewer.request, 'login', credentials)
    await reviewer.goto('/#/rollover')
    const table = reviewer.getByRole('table', { name: '交易日切换记录' })
    await table.getByRole('button', { name: '复核', exact: true }).click()
    await reviewer.getByLabel('复核意见').fill('核清独立凭据')
    await reviewer.getByRole('button', { name: '通过并切换' }).click()
    await reviewer.getByRole('button', { name: '确认提交' }).click()
    await expect(table).toContainText('已切换')
    await expect(reviewer.getByText('2026-12-28 开账快照', { exact: false })).toBeVisible()
    await expect(reviewer.getByText('系统业务日期', { exact: true }).locator('..')).toContainText(
      '2026-12-25',
    )
    await expect(reviewer.getByText('账户交易日期', { exact: true }).locator('..')).toContainText(
      '2026-12-28',
    )
    await reviewer.setViewportSize({ width: 390, height: 844 })
    expect(await reviewer.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
  } finally {
    await reviewer.close()
  }
})
