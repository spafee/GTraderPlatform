import { test, expect, type Page } from '@playwright/test'
import { readFile } from 'node:fs/promises'
import { login } from './login'

const account = '8001001'
const path = '/#/trial?day=2026-12-25&account=' + account
const dialog = (page: Page) => page.getByRole('dialog')
function historyRow(page: Page, id: string) {
  return page
    .getByRole('table', { name: '试算历史' })
    .getByRole('row')
    .filter({ has: page.getByRole('button', { name: '#' + id, exact: true }) })
}
async function createReviewer(admin: Page, peer: Page) {
  const suffix = Date.now(),
    name = '试算复核' + suffix,
    username = 'trial_r_' + suffix,
    password = 'TrialReviewer-' + suffix
  async function create(kind: string, payload: Record<string, unknown>) {
    const response = await admin.request.post('/api/access/' + kind, {
      headers: { 'X-GTrader-Request': '1' },
      data: { version: 0, reason: '单户试算独立复核验证', ...payload },
    })
    expect(response.ok(), await response.text()).toBe(true)
  }
  await create('roles', {
    name,
    permissions: ['accounts.read', 'trades.read', 'funds.read', 'settlement.read', 'review'],
  })
  await create('groups', { name, role: name, allAccounts: false, groups: [], accounts: [account] })
  await create('users', { group: name, username, password, enabled: true })
  await peer.goto('/')
  await peer.locator('[name=username]').fill(username)
  await peer.locator('[name=password]').fill(password)
  await peer.getByRole('button', { name: '登录', exact: true }).click()
  await expect(peer.getByRole('heading', { level: 1, name: '系统总览' })).toBeVisible()
  await peer.goto(path)
  await expect(peer.getByLabel('试算范围', { exact: true }).locator('option')).toHaveCount(1)
  await expect(peer.getByLabel('试算范围', { exact: true })).toHaveValue('account')
}
async function submit(page: Page, note: string) {
  const modal = dialog(page)
  await modal.getByLabel('试算原因').fill(note)
  await modal.getByRole('button', { name: '提交复核', exact: true }).click()
  await expect(modal).toContainText(note)
  const [reply] = await Promise.all([
    page.waitForResponse(
      (r) => new URL(r.url()).pathname === '/api/settlements' && r.request().method() === 'POST',
    ),
    modal.getByRole('button', { name: '确认提交复核' }).click(),
  ])
  expect(reply.ok(), await reply.text()).toBe(true)
  const result = await reply.json()
  expect(result).toMatchObject({ state: 'pending', frozen: true, scope: 'account', target: account })
  await expect(modal).toBeHidden()
  await expect(historyRow(page, result.id)).toContainText('待复核')
  return result.id as string
}
async function review(peer: Page, admin: Page, id: string, approve: boolean) {
  await peer.getByRole('button', { name: '刷新试算历史' }).click()
  await historyRow(peer, id).getByRole('button', { name: '复核', exact: true }).click()
  const modal = dialog(peer)
  await expect(modal).toContainText('正式结算保持冻结')
  await expect(modal.getByRole('button', { name: '导出试算单' })).toHaveCount(0)
  await modal.getByLabel('复核意见').fill('已核查试算依据和冻结原因')
  const decision = approve ? '批准' : '驳回'
  await modal.getByRole('button', { name: decision, exact: true }).click()
  await modal.getByRole('button', { name: '确认' + decision, exact: true }).click()
  await expect(modal).toBeHidden()
  await expect(historyRow(peer, id)).toContainText('已' + decision)
  await admin.getByRole('button', { name: '刷新试算历史' }).click()
  await expect(historyRow(admin, id)).toContainText('已' + decision)
}

test('selecting scope isolates system, regulatory market, exchange and full groups without submitting', async ({
  page,
}) => {
  await login(page, 'admin')
  await page.goto('/#/trial?day=2026-12-24')
  const scope = page.getByLabel('试算范围', { exact: true })
  const target = page.getByLabel('试算目标')
  const modal = dialog(page)
  for (const [kind, code, label] of [
    ['system', '', '全系统'],
    ['market', 'CN', '监管市场'],
    ['exchange', 'CFFEX', '交易所'],
    ['group', '自营交易', '账户组'],
  ]) {
    await scope.selectOption(kind)
    if (code) await target.selectOption(code)
    await page.getByRole('button', { name: '预览试算' }).click()
    await expect(modal).toContainText('2026-12-24 · ' + label)
    await expect(modal.getByRole('table', { name: '检查进度' })).toContainText('正式结算')
    await expect(modal).toContainText('正式结算保持冻结')
    await modal.getByRole('button', { name: '关闭', exact: true }).click()
    await expect(modal).toBeHidden()
  }
})

test('frozen account trial, independent review, archived CSV, correction and recomputation preserve each snapshot', async ({
  page,
  browser,
}) => {
  test.setTimeout(65000)
  await login(page, 'admin')
  const peer = await browser.newPage({ viewport: { width: 390, height: 844 } })
  try {
    await createReviewer(page, peer)
    await page.goto(path)
    const modal = dialog(page)
    const preview = page.getByRole('button', { name: '预览试算' })
    await preview.click()
    await expect(modal).toContainText('统一样本序号 1000')
    await modal.getByRole('button', { name: /核查事项/ }).click()
    await expect(modal.getByRole('table', { name: '核查事项' })).toContainText('8001001-O6')
    await modal.getByRole('button', { name: /成交与费用/ }).click()
    const fills = modal.getByRole('table', { name: '成交与费用' })
    await expect(fills.getByRole('row').filter({ hasText: '8001001-F4' })).toContainText('已更正')
    await expect(fills.getByRole('row').filter({ hasText: '8001001-F5' })).toContainText('不可用')
    await modal.getByRole('button', { name: /资金核对/ }).click()
    await expect(modal.getByRole('table', { name: '资金核对' })).toContainText('USD')
    await modal.getByRole('button', { name: /持仓试算/ }).click()
    await expect(modal.getByRole('table', { name: '持仓试算' })).toContainText('4,142.15')
    const first = await submit(page, '核验样本试算及未决委托')
    await historyRow(page, first).getByRole('button', { name: '查看' }).click()
    await expect(modal).toContainText('本人申请')
    await expect(modal.getByRole('button', { name: '批准', exact: true })).toHaveCount(0)
    await modal.getByRole('button', { name: '关闭', exact: true }).click()
    await review(peer, page, first, true)
    await historyRow(page, first).getByRole('button', { name: '查看' }).click()
    const download = page.waitForEvent('download')
    await modal.getByRole('button', { name: '导出试算单' }).click()
    const csv = await readFile(await (await download).path(), 'utf8')
    expect(csv).toContain('IF2701')
    expect(csv).toContain(account)
    await modal.getByRole('button', { name: '更正试算价' }).click()
    await page.getByLabel('更正合约').selectOption('IF2701')
    await page.getByLabel('假设结算价').fill('4143.20000000')
    await preview.click()
    const changes = modal.getByRole('table', { name: '批次差异' })
    await expect(changes).toContainText('试算结算价')
    await expect(changes).toContainText('4,143.2')
    const second = await submit(page, '更正仅用于假设价对比')
    await review(peer, page, second, true)
    await historyRow(page, second).getByRole('button', { name: '查看' }).click()
    await modal.getByRole('button', { name: '发起重算' }).click()
    await preview.click()
    await expect(changes).toContainText('试算结算价')
    const third = await submit(page, '重新读取已维护资料')
    await review(peer, page, third, false)
    await historyRow(page, first).getByRole('button', { name: '选为基准' }).click()
    await historyRow(page, second).getByRole('button', { name: '对比', exact: true }).click()
    await expect(changes).toContainText('4,143.2')
    await expect(modal).toContainText('对比批次 #' + first)
    await expect(modal.getByRole('button', { name: '批准', exact: true })).toHaveCount(0)
    expect(await peer.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
  } finally {
    await peer.close()
  }
})
