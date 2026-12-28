import { expect, test, type Page } from '@playwright/test'
import { login } from './login'

const day = '2026-12-23'

async function confirm(page: Page, action: 'capture' | 'observe') {
  const [reply] = await Promise.all([
    page.waitForResponse(
      (response) =>
        new URL(response.url()).pathname === '/api/platform/' + action &&
        response.request().method() === 'POST',
      { timeout: 30000 },
    ),
    page
      .getByRole('button', { name: action === 'capture' ? '确认采集' : '确认核验', exact: true })
      .click(),
  ])
  expect(reply.ok()).toBe(true)
  const { frame } = await reply.json()
  expect(frame).toMatchObject({
    day,
    account: '8001012',
    contract: 'DEMO99',
    strategy: 'MEMSIM',
    price: '99',
    lots: 1,
  })
  expect(frame.order).toMatch(/^O-20261223-\d+$/)
  expect(frame.fill).toMatch(/^F-20261223-\d+$/)
  return frame
}

test('offline process capture and receipt yield one persistent platform order and one matching fill', async ({
  page,
}) => {
  test.skip(!process.env.MANAGER_TEST_SOURCE, '需要独立离线模拟进程')
  test.setTimeout(80000)
  await login(page, 'admin')
  await page.goto('/#/platform')
  await expect(page.locator('input[type="date"]')).toHaveValue(day)
  const reason = page.getByPlaceholder('填写采集或核验原因')
  await reason.fill('核对独立离线模拟委托和成交')
  await page.getByRole('button', { name: '采集模拟日', exact: true }).click()
  const captured = await confirm(page, 'capture')
  const row = page.getByRole('row').filter({ hasText: day })
  await expect(row).toContainText('已准备')
  await expect(row).toContainText('DEMO99')
  await reason.fill('核对原始模拟日回执及截止序号')
  await row.getByRole('button', { name: '核验回执', exact: true }).click()
  expect(await confirm(page, 'observe')).toEqual(captured)
  await expect(page.getByText('已核验最新凭据')).toBeVisible()
  await row.getByText('查看交易', { exact: true }).click()
  await expect(page).toHaveURL(/#\/trading\?/)
  const query = new URLSearchParams(new URL(page.url()).hash.split('?')[1])
  expect(Object.fromEntries(query)).toMatchObject({ source: 'platform', day, account: '8001012' })
  const orders = page.getByRole('table', { name: '委托', exact: true })
  await expect(orders).toContainText(captured.order)
  await page.reload()
  await expect(page.getByLabel('交易来源')).toHaveValue('platform')
  await expect(page.getByLabel('查询交易日')).toHaveValue(day)
  await expect(orders.locator('tbody tr')).toHaveCount(1)
  await expect(orders).toContainText(captured.order)
  await expect(orders).toContainText('全成')
  await expect(orders).toContainText('MEMSIM')
  await expect(orders).not.toContainText('IF2701')
  await page
    .getByRole('navigation', { name: '交易分类' })
    .getByRole('button', { name: '成交', exact: true })
    .click()
  const fills = page.getByRole('table', { name: '成交', exact: true })
  await expect(fills).toContainText(captured.fill)
  await page.reload()
  await expect(fills.locator('tbody tr')).toHaveCount(1)
  await expect(fills).toContainText(captured.fill)
  await expect(fills).toContainText(captured.order)
  await expect(fills).toContainText('8001012')
  await expect(fills).toContainText('DEMO99')
  await expect(fills).toContainText('原样有效')
})
