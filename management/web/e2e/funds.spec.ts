import { test, expect, type Page } from '@playwright/test'
import { login, firstLogin, firstLoginApi } from './login'

async function fixture(page: Page, path: string, data: Record<string, unknown>) {
  const response = await page.request.post('/api/' + path, {
    headers: { 'X-GTrader-Request': '1' },
    data: { reason: '离线资金验证', ...data },
  })
  expect(response.ok(), await response.text()).toBe(true)
  return response.json()
}
const row = (page: Page, label: string) =>
  page.getByRole('table', { name: '资金申请' }).getByRole('row').filter({ hasText: label })
const cny = (page: Page) =>
  page
    .getByRole('table', { name: '分币种资金' })
    .getByRole('row')
    .filter({ hasText: 'CNY' })
    .locator('td')
async function cnyColumn(page: Page, title: string) {
  const headers = await page
    .getByRole('table', { name: '分币种资金' })
    .getByRole('columnheader')
    .allTextContents()
  const col = headers.indexOf(title)
  expect(col).toBeGreaterThanOrEqual(0)
  return cny(page).nth(col)
}
async function submit(page: Page, reason: string) {
  const dialog = page.getByRole('dialog')
  await dialog.locator('[name=reason]').fill(reason)
  await dialog.getByRole('button', { name: '预览申请' }).click()
  await expect(dialog).toContainText('提交后冻结')
  await expect(dialog).toContainText(reason)
  await dialog.getByRole('button', { name: '提交申请' }).click()
  await expect(dialog).toBeHidden()
}
async function approve(page: Page, kind: string) {
  await row(page, kind).getByRole('button', { name: '复核', exact: true }).click()
  const dialog = page.getByRole('dialog')
  await dialog.getByLabel('复核意见').fill('已核对用途和金额')
  await dialog.getByRole('button', { name: '批准', exact: true }).click()
  await dialog.getByRole('button', { name: '确认批准' }).click()
  await expect(dialog).toBeHidden()
  await expect(row(page, kind)).toContainText('已批准')
}

test('mandate gating, deposit, independent review, held reversal and linked ledger', async ({
  page,
  browser,
}) => {
  await login(page, 'admin')
  const suffix = Date.now(),
    id = '0091' + suffix,
    role = '资金复核' + suffix,
    username = 'fund_r_' + suffix,
    password = 'Sim-Review-' + suffix
  await fixture(page, 'accounts', {
    id,
    name: '资金专用模拟户',
    group: '自营交易',
    status: '正常',
    marginRate: '14',
    openRate: '0.003',
    closeRate: '0.003',
    todayRate: '0.03',
  })
  await fixture(page, 'access/roles', {
    name: role,
    version: 0,
    permissions: ['accounts.read', 'funds.read', 'mandates.read', 'review'],
  })
  await fixture(page, 'access/groups', {
    name: role,
    version: 0,
    role,
    allAccounts: false,
    groups: [],
    accounts: [id],
  })
  await fixture(page, 'access/users', { username, password, group: role, enabled: true, version: 0 })
  const path = '/#/funds?account=' + id
  const open = page.getByRole('button', { name: '发起资金申请' })
  const form = page.getByRole('dialog')
  await page.goto(path)
  await expect(cny(page).nth(1)).toHaveText('不可用')
  await open.click()
  await expect(form.locator('option[value=deposit]')).toBeDisabled()
  await expect(form.locator('option[value=withdraw]')).toBeDisabled()
  await form.getByRole('button', { name: '取消' }).click()
  const grant = await fixture(page, 'mandates', {
    accounts: [id],
    from: '2026-12-25',
    until: '',
    policy: { markets: [], products: [], contracts: [], rights: ['deposit', 'withdraw'] },
  })
  const peer = await browser.newPage({ viewport: { width: 390, height: 844 } })
  try {
    await peer.goto('/')
    await firstLogin(peer, username, password)
    await expect(peer.getByRole('heading', { name: '系统总览', level: 1 })).toBeVisible()
    await fixture(peer, 'mandates/' + grant.ids[0] + '/review', { approve: true })
    await page.getByRole('button', { name: '刷新资金' }).click()
    await expect(page.getByText('可入金', { exact: true })).toBeVisible()
    await open.click()
    await form.locator('[name=kind]').selectOption('deposit')
    await form.locator('[name=amount]').fill('156.72')
    await submit(page, '离线入金')
    await expect(row(page, '入金')).toContainText('待复核')
    await row(page, '入金').getByRole('button', { name: '详情' }).click()
    await expect(form).toContainText('本人申请')
    await form.getByRole('button', { name: '关闭', exact: true }).click()
    await peer.goto(path)
    await expect(peer.getByRole('button', { name: '发起资金申请' })).toHaveCount(0)
    await approve(peer, '入金')
    await page.getByRole('button', { name: '刷新资金' }).click()
    await expect(cny(page).nth(4)).toHaveText('156.72')
    await expect(await cnyColumn(page, '可办理扣款')).toHaveText('156.72')
    await row(page, '入金').getByRole('button', { name: '冲正' }).click()
    await submit(page, '离线冲正')
    await expect(row(page, '冲正')).toContainText('待复核')
    await expect(await cnyColumn(page, '申请冻结')).toHaveText('156.72')
    await expect(cny(page).nth(4)).toHaveText(/^0(?:\.0+)?$/)
    await peer.getByRole('button', { name: '刷新资金' }).click()
    await approve(peer, '冲正')
    await page.getByRole('button', { name: '刷新资金' }).click()
    await expect(row(page, '冲正')).toContainText('已批准')
    await expect(await cnyColumn(page, '申请冻结')).toHaveText(/^0(?:\.0+)?$/)
    await expect(row(page, '入金').getByRole('button', { name: '冲正' })).toHaveCount(0)
    await row(page, '冲正').getByRole('link', { name: '流水' }).click()
    await expect(page).toHaveURL(/#\/ledger\?request=\d+$/)
  } finally {
    await peer.close()
  }
})

test('missing foreign balances stay unavailable and viewer can inspect the simulated USD book', async ({
  page,
}) => {
  await login(page, 'viewer')
  await page.goto('/#/funds?account=8001001')
  const table = page.getByRole('table', { name: '分币种资金' })
  await expect(table).toContainText('USD')
  await table.getByRole('button', { name: 'USD' }).click()
  await expect(page.getByRole('dialog')).toContainText('1,000.00')
  await page.getByRole('dialog').getByRole('button', { name: '关闭', exact: true }).click()
  await page.locator('#fund-filter-currency').fill('zzz')
  await expect(page.getByText(/尚无余额记录/)).toBeVisible()
  await expect(table).not.toContainText('USD')
  await expect(page.getByRole('button', { name: '发起资金申请' })).toHaveCount(0)
})

test('分级经办、初审与终审分别办理，初审保留冻结', async ({ page, browser, baseURL }) => {
  await login(page, 'admin')
  const suffix = String(Date.now()),
    id = '0089' + suffix
  await fixture(page, 'accounts', {
    id,
    name: '分级审批模拟户',
    group: '自营交易',
    status: '正常',
    marginRate: '14',
    openRate: '0.003',
    closeRate: '0.003',
    todayRate: '0.03',
  })
  const path = '/#/funds?account=' + id
  const maker = await browser.newPage({ baseURL })
  const first = await browser.newPage({ baseURL, viewport: { width: 390, height: 844 } })
  try {
    for (const [client, permission, prefix] of [
      [maker, 'funds.submit', 'mk'],
      [first, 'review', 'ck'],
    ] as const) {
      const username = prefix + suffix,
        password = 'Demo-Review-' + suffix
      await fixture(page, 'access/roles', {
        name: username,
        permissions: ['accounts.read', 'funds.read', permission],
      })
      await fixture(page, 'access/groups', {
        name: username,
        role: username,
        allAccounts: false,
        groups: [],
        accounts: [id],
      })
      await fixture(page, 'access/users', { username, password, group: username, enabled: true })
      await firstLoginApi(client.request, { username, password })
    }
    await maker.goto(path)
    await maker.getByRole('button', { name: '发起资金申请' }).click()
    const edit = maker.getByRole('dialog')
    await edit.locator('[name=kind]').selectOption('adjust')
    await edit.locator('[name=amount]').fill('56.72')
    await submit(maker, '补入模拟资金')
    await expect(row(maker, '人工调整')).toContainText('待初审')
    await first.goto(path)
    await row(first, '人工调整').getByRole('button', { name: '复核' }).click()
    const check = first.getByRole('dialog')
    await check.getByLabel('复核意见').fill('初审核对凭证')
    await check.getByRole('button', { name: '初审通过' }).click()
    await expect(check).toContainText('当前冻结保持不变')
    await check.getByRole('button', { name: '确认初审通过' }).click()
    await expect(row(first, '人工调整')).toContainText('待终审')
    await expect(row(first, '人工调整').getByRole('button', { name: '复核' })).toHaveCount(0)
    await page.goto(path)
    await row(page, '人工调整').getByRole('button', { name: '复核' }).click()
    const final = page.getByRole('dialog')
    await expect(final).toContainText('初审核对凭证')
    await final.getByLabel('复核意见').fill('终审核对通过')
    await final.getByRole('button', { name: '终审通过' }).click()
    await final.getByRole('button', { name: '确认终审过账' }).click()
    await expect(row(page, '人工调整')).toContainText('已批准')
    await expect(await cnyColumn(page, '可办理扣款')).toHaveText('56.72')
    const request = (
      await row(page, '人工调整')
        .getByRole('button', { name: /^#\d+$/ })
        .innerText()
    ).slice(1)
    await page.goto('/#/audit')
    await page.getByRole('button', { name: '更多筛选' }).click()
    await page.locator('[name=audit-target]').fill(request)
    await page.getByRole('button', { name: '查询', exact: true }).click()
    const log = page.getByRole('table', { name: '操作日志' })
    const dialog = page.getByRole('dialog', { name: '操作记录' })
    for (const [action, stages] of [
      ['提交资金申请', ['待初审']],
      ['初审通过资金申请', ['待初审', '待终审']],
      ['通过资金申请', ['待终审', '已过账']],
    ] as const) {
      const event = log.getByRole('row').filter({ has: page.getByText(action, { exact: true }) })
      await event.getByRole('button', { name: '查看详情' }).click()
      await expect(dialog).not.toContainText('开市状态')
      await expect(dialog.getByRole('row').filter({ hasText: '审批状态' }).getByRole('cell')).toHaveText(
        ['审批状态', ...stages],
      )
      if (action === '提交资金申请') {
        await expect(dialog.getByRole('row').filter({ hasText: '资金申请编号' })).toContainText(request)
      }
      await expect(dialog.getByRole('link', { name: '查看资金申请' })).toHaveAttribute(
        'href',
        '#/funds?id=' + request,
      )
      if (action !== '通过资金申请') {
        await dialog.getByRole('button', { name: '关闭', exact: true }).last().click()
        await expect(dialog).toBeHidden()
      }
    }
    await dialog.getByRole('link', { name: '查看资金流水' }).click()
    await expect(page).toHaveURL('/#/ledger?request=' + request)
    await expect(page.getByRole('button', { name: '#' + request, exact: true }).first()).toBeVisible()
  } finally {
    await first.close()
    await maker.close()
  }
})

test('资金日志按申请定位，只读审计岗不显示资金入口', async ({ page, browser, baseURL }) => {
  await login(page, 'admin')
  const suffix = String(Date.now())
  const input = {
    clientId: 'audit-' + suffix,
    kind: 'adjust',
    account: '8001010',
    currency: 'CNY',
    amount: '12.45',
    reason: '核对资金审计' + suffix,
  }
  const { token } = await fixture(page, 'funds/preview', input)
  const { id } = await fixture(page, 'funds/requests', { ...input, token })
  const username = 'au' + suffix
  const password = 'Demo-Audit-' + suffix
  await fixture(page, 'access/roles', { name: username, permissions: ['audit.read'] })
  await fixture(page, 'access/groups', { name: username, role: username, allAccounts: true })
  await fixture(page, 'access/users', { username, password, group: username, enabled: true })
  async function openRecord(client: Page) {
    await client.goto('/#/audit')
    await client.locator('[name=log-search]').fill(input.reason)
    await client.getByRole('button', { name: '查询', exact: true }).click()
    const log = client.getByRole('table', { name: '操作日志' })
    await log
      .getByRole('row')
      .filter({ hasText: input.reason })
      .getByRole('button', { name: '查看详情' })
      .click()
    const dialog = client.getByRole('dialog', { name: '操作记录' })
    await expect(dialog).toContainText('待复核')
    return dialog
  }
  const admin = await openRecord(page)
  await admin.getByRole('link', { name: '查看资金申请' }).click()
  await expect(page).toHaveURL('/#/funds?id=' + id)
  await expect(row(page, '人工调整')).toHaveCount(1)
  await expect(row(page, '人工调整')).toContainText('#' + id)
  const reader = await browser.newPage({ baseURL, viewport: { width: 390, height: 844 } })
  try {
    await firstLoginApi(reader.request, { username, password })
    const audit = await openRecord(reader)
    await expect(audit.getByRole('navigation', { name: '资金核对' })).toHaveCount(0)
  } finally {
    await reader.close()
  }
})
