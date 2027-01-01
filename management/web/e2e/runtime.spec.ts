import { test, expect } from '@playwright/test'

const pages =
  'home preopen accounts stats reports approvals counter-accounts directory account-links mandates rates funds ledger reconcile trading risk risk-control platform reference calendar settlement trial release rollover parameters policy monitor access audit'.split(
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
  await expect(links).toHaveCount(pages.length)
  const titles = await links.allTextContents()
  for (const [index, id] of pages.entries()) {
    const link = page.locator('nav a[href="#/' + id + '"]')
    await link.click()
    await expect(page.locator('h1')).toHaveText(titles[index].trim())

    const main = page.locator('main')
    await expect(main.getByRole('radiogroup', { name: '工作区' })).toHaveCount(0)
    await expect(main).not.toContainText('业务办理')
    await expect(main).not.toContainText('自营一号')
    await expect(page.locator('body')).not.toContainText('演示环境')
    if (['home', 'accounts', 'stats', 'risk'].includes(id)) {
      await expect(main.locator('.vxe-body--row').first()).toBeVisible()
      await expect(main).toContainText('原始最小单位')
      if (id === 'accounts') {
        await page.getByRole('button', { name: '表格设置' }).click()
        const settings = page.getByRole('dialog', { name: '表格设置' })
        await expect(settings.getByLabel('交易段', { exact: true })).toBeChecked()
        await expect(settings.getByLabel('交易编号', { exact: true })).toBeDisabled()
        await settings.getByRole('button', { name: '取消' }).click()
        await expect(settings).not.toBeVisible()
        const detail = page.getByRole('region', { name: '账户详情' })
        await detail.getByRole('button', { name: '费率' }).click()
        await expect(detail).toContainText('每手手续费')
        await detail.getByText('查看委托、成交与持仓').click()
        const drawer = page.getByRole('dialog').last()
        for (const label of ['委托', '成交', '持仓']) {
          await drawer.getByRole('button', { name: label, exact: true }).click()
          await expect(
            drawer.getByRole('table', { name: label }).locator('tbody tr').first(),
          ).toBeVisible()
        }
        await page.keyboard.press('Escape')
        await expect(drawer).not.toBeVisible()
        const local = page.locator('input[name=filter]')
        await local.fill('10')
        await local.press('Enter')
        await expect(main).toContainText('1 户')
        await local.fill('')
        await local.press('Enter')
        await expect(main).toContainText('2 户')
      }
    } else if (['funds', 'ledger', 'reconcile'].includes(id)) {
      const rows = main.locator('.trading-funds')
      await expect(rows.locator('tbody tr').first()).toBeVisible()
      if (id === 'ledger') {
        await rows.getByText('下一页', { exact: true }).click()
        await expect(rows).toContainText('第 2 页')
        await rows.getByText('上一页', { exact: true }).click()
      }
    } else if (id === 'reports') {
      for (const name of ['实际成交', '实际委托', '实际费用', '实际持仓', '实际资金']) {
        await main.getByRole('button', { name, exact: true }).click()
        await expect(
          main
            .getByRole('table', { name: name + '汇总' })
            .locator('tbody tr')
            .first(),
        ).toBeVisible()
      }
    } else if (id === 'trading') {
      await expect(main.locator('table[aria-label="委托"] tbody tr').first()).toBeVisible()
      await expect(main).not.toContainText('持续交易观测')
      await main.getByRole('button', { name: '更正与冲销', exact: true }).click()
      await main
        .getByRole('table', { name: '更正与冲销' })
        .getByRole('button', { name: '详情' })
        .first()
        .click()
      const trail = page.getByRole('region', { name: '成交修订记录' })
      await expect(trail).toContainText('原始成交')
      await expect(trail).toContainText('更正编号')
      await expect(trail).toContainText('版本 0 → 1')
      await page.keyboard.press('Escape')
      await expect(trail).not.toBeVisible()
    } else if (id === 'monitor') {
      await expect(main.getByText('交易进程核账明细')).toBeVisible()
      await main.getByLabel('核账分类').selectOption('ledger')
      await expect(main.getByRole('region', { name: '运行依据' })).toContainText('批次 business')
    } else if (id === 'counter-accounts') {
      await expect(main.getByText('新增柜台账户')).toBeVisible()
    } else if (id === 'account-links') {
      await expect(main.getByText('核账交易编号')).toBeVisible()
    } else if (id === 'preopen') {
      await expect(main.getByRole('heading', { name: '拟交易场景' })).toBeVisible()
      await expect(main.getByRole('table', { name: '开盘前检查结果' })).toHaveCount(0)
    } else if (!['access', 'audit'].includes(id)) {
      const panel = main.locator('[data-business="' + id + '"]')
      await expect(panel.locator('tbody tr').first()).toBeVisible()
      if (id === 'directory') {
        await expect(panel.getByRole('columnheader', { name: '交易编号' })).toBeVisible()
        await expect(panel.locator('a[href*="portfolio=run"]').first()).toBeVisible()
      }
      if (id === 'rollover') await expect(panel.locator('tbody tr').first()).toContainText('不可用')
      else await expect(panel).not.toContainText('不可用')
      if (id === 'settlement') {
        await main.locator('a[href="#/rollover"]').click()
        await expect(main.locator('[data-business="rollover"] tbody tr').first()).toBeVisible()
      }
    } else await expect(main.locator(':scope > :last-child')).toBeVisible()
  }
  expect(errors).toEqual([])
})
