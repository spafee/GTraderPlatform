import { expect, test } from '@playwright/test'
import { login, firstLogin } from './login'

test('权限模板申请、独立复核、按日试算和手机端受限提示', async ({ page, browser }) => {
  await login(page, 'admin')
  const suffix = String(Date.now())
  const username = 'review_' + suffix,
    password = 'Test-Review-' + suffix
  const create = async (kind: string, fields: Record<string, unknown>) => {
    const response = await page.request.post('/api/access/' + kind, {
      headers: { 'X-GTrader-Request': '1' },
      data: { ...fields, version: 0, reason: '独立复核用例' },
    })
    expect(response.status(), await response.text()).toBe(200)
  }
  const role = '独立复核' + suffix
  await create('roles', { name: role, permissions: ['accounts.read', 'mandates.read', 'review'] })
  await create('groups', { name: role, role, allAccounts: false, groups: [], accounts: ['8001001'] })
  await create('users', { username, password, enabled: true, group: role })
  await page.goto('/#/mandates?account=8001001')
  const dialog = page.getByRole('dialog')
  const btn = (name: string) => dialog.getByRole('button', { name, exact: true })
  await expect(page.getByText('当日无有效授权', { exact: false })).toBeVisible()
  await page.getByRole('button', { name: '权限模板', exact: true }).click()
  const name = '入金模板' + suffix
  await dialog.getByRole('textbox', { name: '模板名称' }).fill(name)
  await dialog.getByRole('checkbox', { name: '入金' }).check()
  await dialog.getByRole('textbox', { name: '操作原因' }).fill('仅允许入金')
  await btn('核对变更').click()
  await expect(dialog).toContainText('禁止交易')
  await btn('确认保存').click()
  await expect(dialog).toHaveCount(0)
  await page.getByRole('button', { name: '申请交易权限', exact: true }).click()
  await dialog.getByLabel('选择权限模板').selectOption(name)
  await expect(dialog).toContainText('入金')
  await dialog.getByRole('textbox', { name: '操作原因' }).fill('单户权限申请')
  await btn('核对变更').click()
  await btn('提交申请').click()
  await expect(dialog).toHaveCount(0)
  const row = page.getByRole('row').filter({ hasText: name })
  await expect(row).toContainText('待复核')
  await row.getByRole('button', { name: '详情' }).click()
  await expect(dialog).toContainText('其他有权限的操作员复核')
  await btn('关闭').click()
  const peer = await browser.newPage({ viewport: { width: 390, height: 844 } })
  try {
    await peer.goto('/')
    await firstLogin(peer, username, password)
    await expect(peer.getByRole('heading', { name: '系统总览', level: 1 })).toBeVisible()
    await peer.goto('/#/mandates?account=8001001')
    await expect(peer.getByRole('button', { name: '申请交易权限' })).toHaveCount(0)
    const decision = peer.getByRole('dialog')
    await peer.getByRole('row').filter({ hasText: name }).getByRole('button', { name: '复核' }).click()
    await decision.getByLabel('复核意见').fill('已核对该账户权限')
    await decision.getByRole('button', { name: '批准', exact: true }).click()
    await decision.getByRole('button', { name: '确认批准' }).click()
    await expect(decision).toHaveCount(0)
    await expect(peer.getByRole('row').filter({ hasText: name })).toContainText('已批准')
    await peer.getByRole('button', { name: '权限试算' }).click()
    await decision.getByLabel('试算业务').selectOption('deposit')
    await decision.getByRole('button', { name: '开始试算' }).click()
    await expect(decision).toContainText('权限检查通过')
    await decision.getByLabel('试算业务').selectOption('withdraw')
    await expect(decision).not.toContainText('权限检查通过')
    await decision.getByRole('button', { name: '开始试算' }).click()
    await expect(decision).toContainText('未授予该资金操作权限')
    expect(await peer.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
    await peer.keyboard.press('Escape')
    await page.reload()
    await page.getByRole('button', { name: '申请撤销授权' }).click()
    await page.getByLabel('撤销原因').fill('暂停账户授权')
    await page.getByRole('button', { name: '提交撤销申请' }).click()
    await expect(page.getByRole('dialog')).toHaveCount(0)
    await peer.reload()
    await peer
      .getByRole('row')
      .filter({ hasText: '撤销授权 #' })
      .getByRole('button', { name: '复核' })
      .click()
    await expect(decision).toContainText('此前已批准的未来授权')
    await decision.getByLabel('复核意见').fill('同意撤销')
    await decision.getByRole('button', { name: '批准', exact: true }).click()
    await decision.getByRole('button', { name: '确认批准' }).click()
    await expect(peer.getByText('当日无有效授权，按未授权处理')).toBeVisible()
  } finally {
    await peer.close()
  }
})
