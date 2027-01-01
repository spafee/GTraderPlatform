import { test, expect } from '@playwright/test'
import { login, firstLogin } from './login'
import { generateKeyPairSync } from 'node:crypto'

test('交易员 MAC 限制默认开启，名单经独立复核后生效', async ({ page, browser }) => {
  await login(page, 'admin')
  const headers = { 'X-GTrader-Request': '1' }
  const id = '93781241',
    trader = 'D' + Date.now(),
    role = '设备复核' + Date.now()
  const username = 'mac_' + Date.now(),
    password = 'Offline-Review-' + Date.now()
  const create = async (path: string, data: object) => {
    const r = await page.request.post('/api/' + path, {
      headers,
      data: { ...data, reason: '设备登录测试' },
    })
    expect(r.status(), await r.text()).toBe(200)
  }
  await create('accounts', {
    id,
    name: '设备测试',
    group: '自营交易',
    status: '正常',
    marginRate: '10',
    openRate: '0',
    closeRate: '0',
    todayRate: '0',
  })
  const r = await page.request.put('/api/accounts/' + id + '/bindings', {
    headers,
    data: { traders: [trader], version: 1, funds: [], counters: [], reason: '设备测试' },
  })
  expect(r.status(), await r.text()).toBe(200)
  await create('access/roles', {
    name: role,
    permissions: ['accounts.read', 'mandates.read', 'review'],
    version: 0,
  })
  await create('access/groups', { name: role, role, allAccounts: true, version: 0 })
  await create('access/users', { username, password, enabled: true, group: role, version: 0 })
  await page.goto('/#/mandates?account=' + id)
  await page.getByRole('button', { name: '交易员登录限制' }).click()
  const d = page.getByRole('dialog')
  await d.getByLabel('交易员编号').fill(trader)
  await d.getByText('查询配置').click()
  await expect(d.getByRole('checkbox')).toBeChecked()
  await expect(d).toContainText('系统默认')
  await d.getByLabel('允许的 MAC 地址').fill('02-ab-cd-00-01-23')
  const key = generateKeyPairSync('ed25519')
    .publicKey.export({ type: 'spki', format: 'der' })
    .subarray(-32)
    .toString('base64')
  await d.getByLabel('客户端公钥').fill(key)
  await d.getByLabel('截止时间（UTC）').fill('2032-11-06T08:30')
  await d.getByLabel('变更原因').fill('登记办公设备')
  await d.getByRole('button', { name: '提交复核' }).click()
  await expect(d).toContainText('待复核')
  await expect(d.getByRole('button', { name: '批准并生效' })).toHaveCount(0)
  const peer = await browser.newPage({ viewport: { width: 390, height: 844 } })
  try {
    await peer.goto('/')
    await firstLogin(peer, username, password)
    await expect(peer.getByRole('heading', { name: '系统总览', level: 1 })).toBeVisible()
    await peer.goto('/#/mandates?account=' + id)
    await peer.getByRole('button', { name: '交易员登录限制' }).click()
    const p = peer.getByRole('dialog')
    await p.getByLabel('交易员编号').fill(trader)
    await p.getByText('查询配置').click()
    await expect(p.getByLabel('允许的 MAC 地址')).toHaveValue('02:AB:CD:00:01:23')
    await expect(p.getByLabel('截止时间（UTC）')).toHaveValue('2032-11-06T08:30')
    await p.getByLabel('复核意见').fill('已核实登记')
    await p.getByRole('button', { name: '批准并生效' }).click()
    await expect(p).toContainText('旧交易会话已失效')
    await d.getByText('查询配置').click()
    await expect(d).toContainText('02:AB:CD:00:01:23')
    await d.getByRole('checkbox').uncheck()
    await expect(d).toContainText('任意网卡')
    await d.getByLabel('交易员编号').fill('another')
    await expect(d.getByRole('checkbox')).toHaveCount(0)
  } finally {
    await peer.close()
  }
})
