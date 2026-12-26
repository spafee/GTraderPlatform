import { expect, test, type Page } from '@playwright/test'
import { login } from './login'

async function navigate(page: Page, title: string) {
  const toggle = page.getByRole('button', { name: '打开菜单' })
  if (await toggle.isVisible()) await toggle.click()
  await page.getByRole('link', { name: title, exact: true }).click()
  await expect(page.getByRole('heading', { name: title, level: 1 })).toBeVisible()
}

async function chooseMarket(page: Page, code: string) {
  await page.locator('#ops-market').fill(code)
  await page.getByRole('option', { name: new RegExp(code) }).click()
}

async function confirmSave(page: Page, reason: string) {
  const dialog = page.getByRole('dialog')
  await dialog.locator('#ops-reason').fill(reason)
  await dialog.getByRole('button', { name: '核对变更' }).click()
  await expect(dialog).toContainText(reason)
  await dialog.getByRole('button', { name: '确认保存' }).click()
  await expect(dialog).toBeHidden()
}

test('market calendar and candidate parameters persist without enabling settlement', async ({
  page,
}) => {
  await login(page, 'admin')
  const code = 'SIM' + Date.now()
  const market = page.getByRole('row').filter({ hasText: code })
  await navigate(page, '基础数据')
  await page.getByRole('button', { name: '新增交易所' }).click()
  await page.locator('#ops-code').fill(code)
  await page.locator('#ops-name').fill('离线验证市场')
  await page.locator('#ops-timezone').fill('Asia/Shanghai')
  await confirmSave(page, '新增模拟市场')
  await expect(market).toContainText('离线验证市场')
  await market.getByRole('button', { name: '编辑' }).click()
  await page.locator('#ops-name').fill('撤销中的草稿')
  await page.getByRole('dialog').getByRole('button', { name: '取消' }).click()
  await expect(page.getByRole('dialog')).toBeHidden()
  await market.getByRole('button', { name: '编辑' }).click()
  await expect(page.locator('#ops-name')).toHaveValue('离线验证市场')
  await page.locator('#ops-name').fill('离线测试市场')
  await confirmSave(page, '修订市场名称')
  await expect(market).toContainText('v2')

  await navigate(page, '结算中心')
  await expect(market).toContainText('未维护')
  await expect(market).toContainText('不可用')
  await expect(market).toContainText('离线测试市场')

  await navigate(page, '交易日历')
  await page.getByRole('button', { name: '新增交易日历' }).click()
  await chooseMarket(page, code)
  await page.locator('#ops-day').fill('2026-12-25')
  await page.locator('.el-select:has(#ops-state)').click()
  await page.getByRole('option', { name: '休市' }).click()
  await confirmSave(page, '模拟单市场休市')
  await expect(market).toContainText('休市')

  await navigate(page, '系统参数')
  await page.getByRole('button', { name: '新增参数草稿' }).click()
  await chooseMarket(page, code)
  await page.locator('.el-select:has(#ops-setting)').click()
  await page.getByRole('option', { name: '风险度预警线' }).click()
  await page.locator('#ops-day').fill('2026-12-25')
  await page.locator('#ops-value').fill('60.12345678')
  await confirmSave(page, '离线预警线演练')
  await expect(market).toContainText('60.12345678%')

  await navigate(page, '结算中心')
  await expect(market).toContainText('休市')
  await expect(market).toContainText('60.12345678%')
  await page.locator('#settle-date').fill('2026-12-24')
  await expect(market).toContainText('未维护')
  await expect(market).not.toContainText('60.12345678%')
  await expect(page.getByText('正式结算与切日已冻结')).toBeVisible()
})
test('read-only operator can query but cannot open FX editor', async ({ page }) => {
  await login(page, 'viewer')
  await navigate(page, '基础数据')
  await page.getByRole('button', { name: '汇率' }).click()
  await page.getByRole('textbox', { name: '查询资料' }).fill('USD')
  await page.getByRole('button', { name: '查询', exact: true }).click()
  await expect(page.getByRole('table', { name: '汇率' })).toContainText('USD')
  await expect(page.getByRole('button', { name: /新增|编辑/ })).toHaveCount(0)
})
