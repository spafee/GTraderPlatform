import { expect, test } from '@playwright/test'
import { login, firstLoginApi } from './login'

test('independent review of exchange floor and account margin trial', async ({
  page,
  browser,
  baseURL,
}) => {
  await login(page, 'admin')
  const role = '费率独立岗',
    group = '费率独立组',
    username = 'ratebrowser',
    password = 'Rate-Sample-123'
  const headers = { 'X-GTrader-Request': '1' }
  for (const [kind, payload] of [
    ['roles', { name: role, permissions: ['accounts.read', 'rates.read', 'review'] }],
    ['groups', { name: group, role, allAccounts: true }],
    ['users', { username, password, group, enabled: true }],
  ] as const) {
    const created = await page.request.post('/api/access/' + kind, {
      headers,
      data: { ...payload, reason: '独立费率复核' },
    })
    expect(created.status()).toBe(200)
  }
  await page.goto('/#/rates')
  await page.getByRole('button', { name: '新增申请' }).click()
  const dialog = page.getByRole('dialog')
  await dialog.getByLabel('层级').selectOption('counter')
  await expect(dialog.getByLabel('作用对象')).toHaveAttribute('placeholder', '柜台账户编号')
  await dialog.getByLabel('层级').selectOption('master')
  await expect(dialog.getByLabel('作用对象')).toHaveAttribute('placeholder', '主账户编号')
  await dialog.getByLabel('层级').selectOption('exchange')
  await dialog.getByLabel('作用对象').fill('CFFEX')
  await dialog.getByLabel('生效日期').fill('2026-12-25')
  await dialog.getByLabel('金额比例').fill('12')
  await dialog.getByRole('button', { name: '复制为新项' }).click()
  await dialog.getByLabel('层级').selectOption('account')
  await dialog.getByLabel('作用对象').fill('8001001')
  await dialog.getByLabel('金额比例').fill('1')
  await dialog.getByLabel('申请原因').fill('独立费率试算')
  await dialog.getByRole('button', { name: '核对申请' }).click()
  await dialog.getByRole('button', { name: '提交复核' }).click()
  const row = page.getByRole('row').filter({ hasText: 'CFFEX' }).first()
  await expect(row).toContainText('待复核')
  await row.getByRole('button', { name: '详情' }).click()
  await expect(dialog).toContainText('其他有复核权限')
  await dialog.getByRole('button', { name: '试算本次调整' }).click()
  const compare = page.getByRole('dialog', { name: /费率调整试算/ })
  await compare.getByRole('button', { name: '从主子账户树选择' }).click()
  const tree = page.getByRole('dialog', { name: '主子账户树' })
  await tree.getByLabel('搜索账户树').fill('8001001')
  await tree.getByLabel('搜索账户树').press('Enter')
  await tree
    .getByRole('button', { name: /8001001/ })
    .first()
    .click()
  await expect(compare.getByLabel('账户编号')).toHaveValue('8001001')
  await compare.getByLabel('合约代码').fill('IF2701')
  await compare.getByLabel('成交价格').fill('100')
  await compare.getByLabel('交易日').fill('2026-12-25')
  await compare.getByRole('button', { name: '开始试算' }).click()
  const impact = compare.getByRole('table', { name: '本次费率调整影响' })
  await expect(impact.getByRole('row').nth(1).getByRole('cell')).toHaveText([
    '不可用',
    '3600.00',
    '不可用',
  ])
  await compare.getByLabel('成交价格').fill('101')
  await expect(impact).toHaveCount(0)
  await compare.getByRole('button', { name: '关闭', exact: true }).click()
  await expect(compare).toHaveCount(0)
  await dialog.getByRole('button', { name: '关闭', exact: true }).click()
  const reviewer = await browser.newPage({ baseURL })
  try {
    await firstLoginApi(reviewer.request, { username, password })
    await reviewer.goto('/#/rates')
    await expect(reviewer.getByRole('button', { name: '新增申请' })).toHaveCount(0)
    await reviewer
      .getByRole('row')
      .filter({ hasText: 'CFFEX' })
      .first()
      .getByRole('button', { name: '复核', exact: true })
      .click()
    await reviewer.getByLabel('复核意见').fill('独立核验')
    await reviewer.getByRole('button', { name: '复核通过' }).click()
    await expect(reviewer.getByRole('row').filter({ hasText: 'CFFEX' }).first()).toContainText('已通过')
  } finally {
    await reviewer.close()
  }
  await page.goto('/#/rates?account=8001001')
  await page.getByRole('button', { name: '参数试算' }).click()
  await expect(dialog.getByLabel('账户编号')).toHaveValue('8001001')
  await dialog.getByLabel('合约代码').fill('IF2701')
  await dialog.getByLabel('成交价格').fill('100')
  await dialog.getByLabel('交易日').fill('2026-12-25')
  await dialog.getByRole('button', { name: '开始试算' }).click()
  await expect(dialog).toContainText('3600.00 CNY')
  await expect(dialog).toContainText('不可用')
  await page.setViewportSize({ width: 390, height: 844 })
  await dialog.getByRole('button', { name: '从主子账户树选择' }).click()
  await expect(tree).toBeVisible()
  expect(await tree.evaluate((el) => el.scrollWidth - el.clientWidth)).toBeLessThanOrEqual(1)
  await tree.getByRole('button', { name: '关闭此对话框', exact: true }).click()
  await expect(tree).toHaveCount(0)
  await expect(dialog.getByLabel('账户编号')).toHaveValue('8001001')
  await expect(dialog).toContainText('3600.00 CNY')
  await dialog.getByRole('button', { name: '从主子账户树选择' }).click()
  await tree.getByLabel('搜索账户树').fill('8001002')
  await tree.getByLabel('搜索账户树').press('Enter')
  await tree
    .getByRole('button', { name: /8001002/ })
    .first()
    .click()
  await expect(dialog.getByLabel('账户编号')).toHaveValue('8001002')
  await expect(dialog.getByLabel('合约代码')).toHaveValue('IF2701')
  await expect(dialog.getByLabel('交易日')).toHaveValue('2026-12-25')
  await expect(dialog.getByLabel('成交价格')).toHaveValue('100')
  await expect(dialog.getByLabel('手数', { exact: true })).toHaveValue('1')
  await expect(dialog).not.toContainText('3600.00 CNY')
  await dialog.getByLabel('账户编号').fill('8001001')
  await dialog.getByRole('button', { name: '开始试算' }).click()
  await expect(dialog).toContainText('3600.00 CNY')
  await dialog.getByLabel('成交价格').fill('101')
  await expect(dialog).not.toContainText('3600.00 CNY')
  await dialog.getByRole('button', { name: '关闭', exact: true }).click()
  await page.setViewportSize({ width: 390, height: 844 })
  await expect(page.getByRole('table', { name: '费率申请历史' })).toBeVisible()
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
})
