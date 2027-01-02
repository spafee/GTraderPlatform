import { expect, test } from '@playwright/test'
import { login, firstLoginApi } from './login'
import { releasePost } from './settled'

test('价格数据分离录入、复核和生效，提交人不可自审', async ({ page, browser, baseURL }) => {
  await login(page, 'admin')
  const role = '价格复核岗',
    group = '结算价格组',
    username = 'pricebrowser',
    password = 'Price-Demo123'
  for (const [key, data] of [
    ['roles', { name: role, permissions: ['accounts.read', 'reference.read', 'review'] }],
    ['groups', { name: group, role, allAccounts: true }],
    ['users', { username, password, group, enabled: true }],
  ] as const)
    await releasePost(page.request, 'access/' + key, { ...data, reason: '核对价格' })
  await page.goto('/#/reference')
  await page.getByRole('button', { name: '价格数据', exact: true }).click()
  const row = page.getByRole('row').filter({ hasText: 'IF2701' })
  await expect(row).toContainText('原有价格')
  await row.getByRole('button', { name: '编辑' }).click()
  await page.locator('#ops-settlement').fill('4004.2')
  await page.locator('#ops-reason').fill('核对结算价')
  await page.getByRole('button', { name: '核对变更' }).click()
  await page.getByRole('button', { name: '提交复核' }).click()
  await expect(row).toContainText('待复核')
  await expect(row).toContainText('4002.4')
  const panel = page.getByRole('region', { name: '结算价复核' })
  await panel.getByRole('button', { name: /查看 #/ }).click()
  await expect(page.getByRole('dialog')).toContainText('须由其他复核人处理')
  await expect(page.getByRole('button', { name: '通过并生效' })).toHaveCount(0)
  await page.getByRole('button', { name: '关闭', exact: true }).click()
  const reviewer = await browser.newPage({ baseURL })
  try {
    await firstLoginApi(reviewer.request, { username, password })
    await reviewer.goto('/#/approvals')
    const task = reviewer.getByRole('row').filter({ hasText: '4004.2' })
    await task.getByRole('button').first().click()
    await reviewer.getByRole('button', { name: '进入业务页' }).click()
    await reviewer.getByRole('button', { name: /复核 #/ }).click()
    await reviewer.getByLabel('结算价复核意见').fill('已核对原始来源')
    await reviewer.getByRole('button', { name: '通过并生效' }).click()
    await expect(reviewer.getByRole('row').filter({ hasText: 'IF2701' })).toContainText('已通过')
    await panel.getByRole('button', { name: '刷新价格' }).click()
    await expect(row).toContainText('已通过')
    await expect(row).not.toContainText('4002.4')
    await page.getByRole('link', { name: '操作日志' }).click()
    const logs = page.getByRole('table', { name: '操作日志' })
    const view = (action: string) =>
      logs.getByRole('row').filter({ hasText: action }).getByRole('button', { name: '查看详情' }).click()
    await view('复核结算价')
    const trace = page.getByRole('region', { name: '结算价追踪' })
    await expect(trace).toContainText('当时发布 v2')
    await expect(trace).toContainText('当前发布价 4004.2')
    await expect(trace).toContainText('已核对原始来源')
    await trace.getByRole('button', { name: '查看申请记录' }).click()
    await view('修改价格数据')
    await expect(trace).toContainText('核对结算价')
    await trace.getByRole('button', { name: '查看复核记录' }).click()
    await expect(logs).toContainText('复核结算价')
    for (const day of ['2026-12-24', '2026-12-25']) {
      await releasePost(page.request, 'ops/price', {
        fields: { day, contract: 'AG2703', prevclose: '98', prevsettle: '99', settlement: '100' },
        version: 0,
        reason: '核对批次',
      })
    }
    await reviewer.getByRole('button', { name: '待复核', exact: true }).click()
    const prices = reviewer.getByRole('region', { name: '结算价复核' })
    await prices.getByRole('button', { name: '刷新价格' }).click()
    const choices = prices.getByRole('checkbox', { name: /选择 AG2703/ })
    await expect(choices).toHaveCount(2)
    await choices.first().check()
    const batch = prices.getByRole('button', { name: /批量复核/ })
    await expect(batch).toBeDisabled()
    await choices.last().check()
    await batch.click()
    const dialog = reviewer.getByRole('dialog', { name: '批量复核结算价' })
    await expect(dialog.getByRole('article')).toHaveCount(2)
    await expect(dialog.getByRole('button', { name: '整批通过并生效' })).toBeDisabled()
    await dialog.getByLabel('批量复核意见').fill('两日价格均须重新核对')
    await dialog.getByRole('button', { name: '整批驳回' }).click()
    await expect(dialog).toHaveCount(0)
    await prices.getByRole('button', { name: '复核记录' }).click()
    await expect(prices.locator('.line').filter({ hasText: '已驳回' })).toHaveCount(2)
  } finally {
    await reviewer.close()
  }
})
