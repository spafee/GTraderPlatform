import { expect, test } from '@playwright/test'
import { login, firstLoginApi } from './login'
import { releasePost } from './settled'

test('management parameters only activate after separate review, then support rollback', async ({
  page,
  browser,
  baseURL,
}) => {
  await login(page, 'admin')
  const role = '管理参数复核岗',
    group = '参数版本测试组',
    username = 'policybrowser',
    password = 'Policy-Demo123'
  for (const [key, data] of [
    ['roles', { name: role, permissions: ['monitor.read', 'review'] }],
    ['groups', { name: group, role, allAccounts: true }],
    ['users', { username, password, group, enabled: true }],
  ] as const)
    await releasePost(page.request, 'access/' + key, { ...data, reason: '离线参数审核' })
  await page.goto('/#/policy')
  await page.getByRole('button', { name: '新建版本' }).click()
  const dialog = page.getByRole('dialog')
  await dialog.getByLabel('监控历史保留', { exact: true }).fill('7')
  await dialog.getByLabel('申请原因').fill('保留最近七天已结束告警')
  await dialog.getByRole('button', { name: '核对申请' }).click()
  await expect(dialog.getByRole('table', { name: '参数差异' })).toContainText('7 天')
  await dialog.getByRole('button', { name: '确认提交' }).click()
  const history = page.getByRole('table', { name: '参数版本记录' })
  await expect(history).toContainText('待复核')
  await history.getByRole('button', { name: '详情' }).first().click()
  await expect(dialog).toContainText('不能复核本人的申请')
  await dialog.getByRole('button', { name: '关闭', exact: true }).click()
  const reviewer = await browser.newPage({ baseURL })
  try {
    await firstLoginApi(reviewer.request, { username, password })
    await reviewer.goto('/#/policy')
    await reviewer.getByRole('button', { name: '复核', exact: true }).click()
    await reviewer.getByLabel('复核意见').fill('保留策略仅影响样本与已结束告警')
    await reviewer.getByRole('button', { name: '通过并生效' }).click()
    await reviewer.getByRole('button', { name: '确认提交' }).click()
    await expect(reviewer.getByRole('table', { name: '参数版本记录' })).toContainText('管理端生效')
    await expect(reviewer.getByRole('button', { name: '新建版本' })).toHaveCount(0)
    await reviewer.getByRole('link', { name: '查看运行监控' }).click()
    await reviewer.getByRole('button', { name: '告警记录', exact: true }).click()
    await expect(reviewer.getByText('已结束告警保留 7 天', { exact: false })).toBeVisible()
    await expect(reviewer.getByRole('button', { name: '账户连接', exact: true })).toHaveCount(0)
  } finally {
    await reviewer.close()
  }
  await page.reload()
  const [file] = await Promise.all([
    page.waitForEvent('download'),
    history.getByRole('button', { name: '导出' }).first().click(),
  ])
  expect(file.suggestedFilename()).toMatch(/^offline-management-v\d+\.json$/)
  await page.getByRole('button', { name: '申请恢复程序默认值' }).click()
  await dialog.getByLabel('申请原因').fill('恢复默认保留策略')
  await dialog.getByRole('button', { name: '核对申请' }).click()
  await dialog.getByRole('button', { name: '确认提交' }).click()
  await expect(history).toContainText('恢复默认')
  await page.getByRole('button', { name: '交易规则', exact: true }).click()
  await expect(page.getByText('未下发、未生效', { exact: false })).toBeVisible()
})
