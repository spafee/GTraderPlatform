import { test, expect } from '@playwright/test'

const pages =
  'home accounts stats reports approvals directory mandates rates funds ledger reconcile trading risk risk-control platform reference calendar settlement trial release rollover parameters policy monitor access audit'.split(
    ' ',
  )
test.skip(process.env.MANAGER_RUNTIME_BROWSER !== '1', 'independent trading process only')
test('runtime administrator visits every business view and original workflow without fixtures', async ({
  page,
}) => {
  test.setTimeout(150000)
  const errors: string[] = []
  page.on('pageerror', (e) => errors.push(e.message))
  page.on('response', (r) => {
    if (r.status() >= 400 && r.url().includes('/api/') && !r.url().endsWith('/me'))
      errors.push(r.status() + ' ' + r.url().split('/api/')[1])
  })
  await page.goto('/')
  await page.locator('[name=username]').fill('admin')
  await page.locator('[name=password]').fill('test-only-fixture-admin')
  await page.getByRole('button', { name: '登录', exact: true }).click()
  const links = page.locator('aside nav a')
  await expect(links).toHaveCount(26)
  const titles = await links.allTextContents()
  for (const [index, id] of pages.entries()) {
    const link = page.locator('nav a[href="#/' + id + '"]')
    await link.click()
    await expect(page.locator('h1')).toHaveText(titles[index].trim())
    if (index < 23) {
      const scope = page.locator('main')
      await expect(scope.locator('tbody tr').first()).toBeVisible()
      if (!['home', 'accounts', 'funds', 'trading'].includes(id)) {
        const panel = page.getByRole('region', { name: '运行依据' })
        await expect(panel).toContainText('批次 business')
        await expect(panel.locator('tbody tr').first()).toBeVisible()
        if (id === 'ledger') {
          await panel.getByText('下一页', { exact: true }).click()
          await expect(panel).toContainText('第 2 页')
          await panel.getByText('上一页', { exact: true }).click()
        }
      }
      await scope.getByText('业务办理', { exact: true }).click()
      await expect(page.getByText(/管理业务日/)).toBeVisible()
      await expect(scope.locator('.source-tabs ~ *').first()).toBeVisible()
    }
    if (id === 'accounts') {
      const local = page.locator('input[name=filter]')
      for (const q of ['914441', '']) {
        await local.fill(q)
        await local.press('Enter')
        await expect(page).toHaveURL(q ? /accounts\?q=914441$/ : /accounts$/)
        await expect(local).toBeVisible()
      }
    }
    if (id === 'settlement') {
      await page.locator('main a[href="#/rollover"]').click()
      await expect(page).toHaveURL(/rollover$/)
      await expect(page.getByText(/管理业务日/)).toBeVisible()
    }
    await expect(page.locator('main > :last-child')).toBeVisible()
    await expect(page.locator('main')).not.toContainText('自营一号')
    await expect(page.locator('body')).not.toContainText('演示环境')
  }
  await page.goto('/#/rollover?schedule=1')
  await expect(page.getByText(/管理业务日/)).toBeVisible()
  expect(errors).toEqual([])
})
