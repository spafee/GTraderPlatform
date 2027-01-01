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

async function openCatalogEditor(page: Page, title: string) {
  await page.getByRole('button', { name: title, exact: true }).click()
  await page.getByRole('button', { name: '新增' + title, exact: true }).click()
}

async function lookup(page: Page, id: string, code: string) {
  await page.locator('#ops-' + id).fill(code)
  await page.getByRole('option', { name: new RegExp('^' + code + '( · |$)') }).click()
}

async function select(page: Page, id: string, title: string) {
  await page.locator('.el-select:has(#' + id + ')').click()
  await page.getByRole('option', { name: title, exact: true }).click()
}

test('dependent lookups, rule bounds and counter code case survive a complete reference workflow', async ({
  page,
}) => {
  await login(page, 'admin')
  await navigate(page, '基础数据')
  const suffix = Date.now()
  const category = 'CAT' + suffix,
    product = 'SIM' + suffix,
    contract = product + '12'
  const row = (code: string) => page.getByRole('row').filter({ hasText: code })
  await openCatalogEditor(page, '品种类别')
  await page.locator('#ops-code').fill(category)
  await page.locator('#ops-name').fill('模拟期货')
  await confirmSave(page, '新增离线品种类别')
  await expect(row(category)).toContainText('模拟期货')

  await openCatalogEditor(page, '品种')
  await page.locator('#ops-code').fill(product)
  await chooseMarket(page, 'SHFE')
  await page.locator('#ops-name').fill('精度验证品种')
  await lookup(page, 'currency', 'CNY')
  await lookup(page, 'category', category)
  await confirmSave(page, '绑定模拟品种')
  await expect(row(product)).toContainText(category)
  await expect(row(product)).toContainText('CNY')

  await openCatalogEditor(page, '合约')
  await page.locator('#ops-code').fill(contract)
  await lookup(page, 'product', product)
  await page.locator('#ops-expires').fill('2037-12-25')
  await page.locator('#ops-multiplier').fill('100')
  await page.locator('#ops-tick').fill('0.00000001')
  await page.locator('#ops-lasttrade').fill('2037-12-26')
  await page.getByRole('button', { name: '核对变更' }).click()
  await expect(page.getByRole('dialog')).toContainText('最后交易日不能晚于到期日')
  await page.locator('#ops-lasttrade').fill('2037-12-23')
  await confirmSave(page, '新增离线合约')
  await expect(row(contract)).toContainText('2037-12-23')
  await expect(row(contract)).toContainText('2037-12-25')
  await expect(row(contract)).toContainText('0.00000001')

  await openCatalogEditor(page, '交易规则')
  await lookup(page, 'contract', contract)
  await page.locator('#ops-day').fill('2037-11-25')
  await page.locator('#ops-minlots').fill('9')
  await page.locator('#ops-maxlots').fill('2')
  await page.locator('#ops-lowerlimit').fill('100.00000001')
  await page.locator('#ops-upperlimit').fill('100.00000002')
  await page.getByRole('button', { name: '核对变更' }).click()
  await expect(page.getByRole('dialog')).toContainText('最小报单量不得超过最大报单量')
  await page.locator('#ops-minlots').fill('1')
  await confirmSave(page, '登记模拟交易规则')
  await expect(row(contract)).toContainText('100.00000002')

  await openCatalogEditor(page, '柜台映射')
  await page.locator('#ops-counter').fill('CT' + suffix)
  await select(page, 'ops-entity', '合约')
  await lookup(page, 'internal', contract)
  await page.locator('#ops-external').fill('ag.Test_123')
  await confirmSave(page, '维护外部合约代码')
  await expect(row(contract)).toContainText('ag.Test_123')
})

test('settlement FX is isolated from realtime and unavailable dates', async ({ page }) => {
  await login(page, 'admin')
  await navigate(page, '基础数据')
  await openCatalogEditor(page, '汇率')
  await lookup(page, 'base', 'USD')
  await lookup(page, 'quote', 'CNY')
  await page.locator('#ops-day').fill('2037-09-18')
  await select(page, 'ops-basis', '结算汇率')
  await page.locator('#ops-rate').fill('7.01400321')
  await confirmSave(page, '添加独立口径报价')
  const table = page.getByRole('table', { name: '汇率' })
  await expect(table).toContainText('7.01400321')
  await expect(page.locator('#fx-base')).toHaveValue('USD')
  await select(page, 'fx-basis', '实时快照')
  await page.getByRole('button', { name: '查询', exact: true }).click()
  await expect(page.getByText(/汇率不可用/)).toBeVisible()
  await expect(table).not.toContainText('7.01400321')
  await select(page, 'fx-basis', '结算汇率')
  await page.locator('#fx-day').fill('2037-09-19')
  await page.getByRole('button', { name: '查询', exact: true }).click()
  await expect(page.getByText(/汇率不可用/)).toBeVisible()
  await expect(table).not.toContainText('7.01400321')
})

test('calendar editor assigns overnight session to a distinct trading day and refreshes the market clock', async ({
  page,
}) => {
  await login(page, 'admin')
  await navigate(page, '交易日历')
  await page.locator('#clock-at').fill('2037-12-24T13:00')
  const clock = page.getByRole('region', { name: '市场时钟' })
  await expect(clock).toContainText('日历未维护')
  await page.getByRole('button', { name: '新增交易日历' }).click()
  await chooseMarket(page, 'SHFE')
  await page.locator('#ops-day').fill('2037-12-25')
  await select(page, 'ops-state', '交易日')
  await select(page, 'ops-daytype', '特殊交易日')
  await confirmSave(page, '维护模拟特殊交易日')
  await expect(page.getByRole('row').filter({ hasText: '2037-12-25' })).toContainText('特殊交易日')

  await openCatalogEditor(page, '交易时段')
  await chooseMarket(page, 'SHFE')
  await page.locator('#ops-day').fill('2037-12-25')
  await page.locator('#ops-slot').fill('NIGHT_1')
  await select(page, 'ops-phase', '夜盘')
  await page.locator('#ops-startday').fill('2037-12-24')
  await page.locator('#ops-starttime').fill('21:00')
  await page.locator('#ops-endday').fill('2037-12-24')
  await page.locator('#ops-endtime').fill('02:30')
  await page.getByRole('button', { name: '核对变更' }).click()
  await expect(page.getByRole('dialog')).toContainText('跨夜请核对当地结束日期')
  await page.locator('#ops-endday').fill('2037-12-25')
  await confirmSave(page, '登记跨夜时段')
  await expect(clock).toContainText('夜盘 · NIGHT_1')
  await expect(clock).toContainText('2037-12-25')
  await page.locator('#clock-at').fill('2037-12-24T18:30')
  await expect(clock).toContainText('不在已维护时段内')
})
