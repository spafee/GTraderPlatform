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
  } finally {
    await reviewer.close()
  }
})
