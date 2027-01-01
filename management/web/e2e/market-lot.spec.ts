import { expect, test } from '@playwright/test'
import { login, firstLoginApi } from './login'
import { releasePost } from './settled'

test('模拟市场上限须逐版双人复核，回退保留原始版本', async ({ page, browser, baseURL }) => {
  await login(page, 'admin')
  const role = '上限复核岗',
    group = '市场上限组',
    username = 'lotbrowser',
    password = 'Policy-Demo123'
  for (const [key, data] of [
    [
      'roles',
      { name: role, permissions: ['accounts.read', 'monitor.read', 'reference.read', 'review'] },
    ],
    ['groups', { name: group, role, allAccounts: true }],
    ['users', { username, password, group, enabled: true }],
  ] as const)
    await releasePost(page.request, 'access/' + key, { ...data, reason: '复核市场上限' })
  await page.goto('/#/parameters')
  const panel = page.getByRole('region', { name: '市场单笔上限' })
  const row = page.getByRole('row').filter({ hasText: 'CFFEX' }).filter({ hasText: '单笔手数上限' })
  await row.getByRole('button', { name: '申请发布' }).click()
  await page.getByLabel('上限变更原因').fill('申请市场单笔上限')
  await page.getByRole('button', { name: '提交申请' }).click()
  await expect(panel).toContainText('待复核')
  await expect(panel.getByRole('button', { name: '复核', exact: true })).toHaveCount(0)
  const risk = page.getByRole('region', { name: '市场风险度预警线' })
  await page
    .getByRole('row')
    .filter({ hasText: 'CFFEX' })
    .filter({ hasText: '风险度预警线' })
    .getByRole('button', { name: '申请发布' })
    .click()
  await page.getByLabel('预警线变更原因').fill('发布预警线')
  await page.getByRole('button', { name: '提交申请' }).click()
  await expect(risk).toContainText('65%')
  await expect(risk).toContainText('待复核')
  const peer = await browser.newPage({ baseURL })
  try {
    await firstLoginApi(peer.request, { username, password })
    await peer.goto('/#/approvals')
    await peer.getByRole('row').filter({ hasText: '市场单笔上限' }).getByRole('button').first().click()
    await peer.getByRole('button', { name: '进入业务页' }).click()
    const peerPanel = peer.getByRole('region', { name: '市场单笔上限' })
    await peerPanel.getByRole('button', { name: '复核', exact: true }).click()
    await peer.getByLabel('上限变更原因').fill('核对上限')
    await peer.getByRole('button', { name: '确认通过' }).click()
    await expect(peerPanel).toContainText('已通过')
    await panel.getByRole('button', { name: '刷新版本' }).click()
    await panel.getByRole('button', { name: '回退' }).click()
    await expect(page.getByRole('dialog')).toContainText('无额外上限')
    await page.getByLabel('上限变更原因').fill('恢复原值')
    await page.getByRole('button', { name: '提交申请' }).click()
    await expect(panel).toContainText('待复核')
    await expect(panel).toContainText('已通过')
    await peer.goto('/#/approvals')
    await peer
      .getByRole('row')
      .filter({ hasText: '市场风险度预警线' })
      .getByRole('button')
      .first()
      .click()
    await peer.getByRole('button', { name: '进入业务页' }).click()
    const line = peer.getByRole('region', { name: '市场风险度预警线' })
    await line.getByRole('button', { name: '复核', exact: true }).click()
    await peer.getByLabel('预警线变更原因').fill('核对市场范围与百分比')
    await peer.getByRole('button', { name: '确认通过' }).click()
    await expect(line).toContainText('已通过')
    await risk.getByRole('button', { name: '刷新版本' }).click()
    await expect(risk).toContainText('已通过')
    await expect(panel).toContainText('待复核')
    await page.getByRole('link', { name: '操作日志' }).click()
    const logs = page.getByRole('table', { name: '操作日志' })
    await logs
      .getByRole('row')
      .filter({ hasText: '复核市场风险度预警线' })
      .getByRole('button', { name: '查看详情' })
      .click()
    const trace = page.getByRole('region', { name: '市场参数追踪' })
    await expect(trace).toContainText('核对市场范围与百分比')
    await expect(trace).toContainText('65%')
    await trace.getByRole('button', { name: '查看申请记录' }).click()
    await expect(logs.getByRole('row')).toHaveCount(2)
    await logs
      .getByRole('row')
      .filter({ hasText: '申请市场风险度预警线' })
      .getByRole('button', { name: '查看详情' })
      .click()
    await expect(trace).toContainText('已通过')
    await trace.getByRole('button', { name: '查看复核记录' }).click()
    await expect(logs).toContainText('复核市场风险度预警线')
  } finally {
    await peer.close()
  }
})
