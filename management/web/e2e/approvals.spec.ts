import { test, expect } from '@playwright/test'
import { login } from './login'

test('personal applications are excluded from own queue; a scoped reviewer opens the correct mandate and sees the outcome', async ({
  page,
  browser,
  baseURL,
}) => {
  await login(page, 'admin')
  const suffix = Date.now(),
    id = '0078' + suffix,
    role = '审批中心' + suffix,
    username = 'approve_' + suffix,
    password = 'Approval-Sim-' + suffix
  const headers = { 'X-GTrader-Request': '1' }
  async function create(path: string, fields: Record<string, unknown>) {
    const response = await page.request.post('/api/' + path, {
      headers,
      data: { reason: role, ...fields },
    })
    expect(response.ok(), await response.text()).toBe(true)
  }
  await create('accounts', {
    id,
    name: '审批中心模拟户',
    group: '资产管理',
    status: '正常',
    marginRate: '14',
    openRate: '0.003',
    closeRate: '0.003',
    todayRate: '0.03',
  })
  await create('access/roles', {
    name: role,
    permissions: ['accounts.read', 'mandates.read', 'review'],
    version: 0,
  })
  await create('access/groups', {
    name: role,
    role,
    allAccounts: false,
    groups: [],
    accounts: [id],
    version: 0,
  })
  await create('access/users', { username, password, group: role, enabled: true, version: 0 })
  await create('mandates', {
    accounts: [id],
    from: '2026-12-25',
    until: '',
    policy: { markets: [], products: [], contracts: [], rights: ['deposit'] },
  })
  await page.goto('/#/approvals?view=mine')
  await page.getByLabel('审批业务').selectOption('mandate')
  await page.getByLabel('审批关键词').fill(id)
  await page.getByRole('button', { name: '查询', exact: true }).click()
  const mine = page.getByRole('table', { name: '我的申请' })
  await expect(mine).toContainText(id)
  await mine.getByRole('button', { name: '详情' }).click()
  await expect(page.getByRole('dialog')).toContainText(role)
  await page.getByRole('dialog').getByRole('button', { name: '关闭', exact: true }).click()
  await page
    .getByRole('navigation', { name: '审批视图' })
    .getByRole('button', { name: /我的待办/ })
    .click()
  await expect(page.getByText('当前范围暂无可复核事项')).toBeVisible()
  const peer = await browser.newPage({ baseURL, viewport: { width: 390, height: 844 } })
  try {
    const auth = await peer.request.post('/api/login', { headers, data: { username, password } })
    expect(auth.ok()).toBe(true)
    await peer.goto('/#/approvals?view=todo')
    const todo = peer.getByRole('table', { name: '我的待办' })
    await expect(todo.locator('tbody tr')).toHaveCount(1)
    await expect(todo).toContainText(id)
    expect(await peer.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
    await todo.getByRole('button', { name: '前往复核' }).click()
    await expect(peer).toHaveURL(/#\/mandates\?/)
    await expect(peer).toHaveURL(new RegExp('account=' + id))
    const target = new URLSearchParams(new URL(peer.url()).hash.split('?')[1]).get('id')
    expect(target).toMatch(/^[1-9][0-9]*$/)
    await expect(peer.getByText('申请 #' + target, { exact: true })).toBeVisible()
    await expect(peer.getByRole('table', { name: '权限变更记录' }).locator('tbody tr')).toHaveCount(1)
    await peer
      .getByRole('table', { name: '权限变更记录' })
      .getByRole('button', { name: '复核', exact: true })
      .click()
    const modal = peer.getByRole('dialog')
    await expect(modal).toContainText(role)
    await modal.getByLabel('复核意见').fill('保留原有权限')
    await modal.getByRole('button', { name: '驳回', exact: true }).click()
    await modal.getByRole('button', { name: '确认驳回' }).click()
    await expect(modal).toBeHidden()
    await peer.goto('/#/approvals?view=history')
    await expect(peer.getByRole('table', { name: '审批记录' })).toContainText('保留原有权限')
    await page
      .getByRole('navigation', { name: '审批视图' })
      .getByRole('button', { name: /我的申请/ })
      .click()
    await expect(mine).toContainText('保留原有权限')
    await expect(mine).toContainText(username)
  } finally {
    await peer.close()
  }
})
