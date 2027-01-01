import { test, expect } from '@playwright/test'
import { login } from './login'

test('个人列顺序、排序与分页跨会话保存，筛选按需载入，不覆盖账户链接', async ({ page }) => {
  await login(page, 'admin')
  await page.goto('/#/accounts?q=8001001')
  const dialog = page.getByRole('dialog', { name: '表格设置' })
  const configure = page.getByRole('button', { name: '表格设置' })
  const detail = page.getByRole('region', { name: '账户详情' })
  await expect(detail).toContainText('8001001')
  await configure.click()
  await expect(dialog.getByLabel('账户编号', { exact: true })).toBeDisabled()
  await dialog.getByLabel('手续费', { exact: true }).check()
  await dialog.getByLabel('当日盈亏', { exact: true }).uncheck()
  await dialog.getByLabel('排序字段').selectOption('fee')
  await dialog.getByLabel('方向').selectOption('asc')
  await dialog.getByLabel('每页').selectOption('10')
  await dialog.getByRole('button', { name: '左移手续费' }).click()
  const read = page.waitForRequest(
    (r) => r.url().includes('/api/accounts?') && r.url().includes('sort=fee'),
  )
  await dialog.getByRole('button', { name: '保存并应用' }).click()
  await expect(dialog).not.toBeVisible()
  expect(Object.fromEntries(new URL((await read).url()).searchParams)).toMatchObject({
    q: '8001001',
    dir: 'asc',
    size: '10',
  })
  const fee = page.getByRole('button', { name: '手续费排序' }).first()
  await expect(fee).toBeVisible()
  await expect(page.getByRole('button', { name: '当日盈亏排序' })).toHaveCount(0)
  await page.context().clearCookies()
  await page.goto('/#/')
  await page.reload()
  await login(page, 'admin')
  await page.goto('/#/accounts?id=8001002')
  await expect(detail).toContainText('8001002')
  await expect(fee).toBeVisible()
  await configure.click()
  await expect(dialog.getByLabel('排序字段')).toHaveValue('fee')
  await expect(dialog.getByLabel('每页')).toHaveValue('10')
  await expect(dialog.getByRole('button', { name: '右移账户状态' })).toBeDisabled()
  await dialog.getByRole('button', { name: '使用默认列和排序' }).click()
  await dialog.getByRole('button', { name: '取消' }).click()
  await expect(fee).toBeVisible()
  await configure.click()
  await dialog.getByRole('button', { name: '载入已存视图' }).click()
  await expect(detail).toContainText('8001001')
  await page.setViewportSize({ width: 390, height: 844 })
  await configure.click()
  await dialog.getByRole('button', { name: '清除已存设置' }).click()
  await expect(dialog).not.toBeVisible()
  await page.reload()
  await expect(page.getByRole('button', { name: '当日盈亏排序' }).first()).toBeVisible()
  await configure.click()
  await expect(dialog.getByRole('button', { name: '载入已存视图' })).toHaveCount(0)
})

test('两个窗口保存冲突后重新读取布局，保留各自账户查询', async ({ page, context }) => {
  await login(page, 'admin')
  const other = await context.newPage()
  await Promise.all([page.goto('/#/accounts?id=8001001'), other.goto('/#/accounts?id=8001002')])
  const open = async (p: typeof page) => {
    await p.getByRole('button', { name: '表格设置' }).click()
    return p.getByRole('dialog', { name: '表格设置' })
  }
  const save = async (d: ReturnType<typeof page.getByRole>) =>
    d.getByRole('button', { name: '保存并应用' }).click()
  let stale = await open(page)
  await stale.getByLabel('每页').selectOption('10')
  await save(stale)
  await expect(stale).not.toBeVisible()
  await other.reload()
  for (const reset of [false, true]) {
    stale = await open(page)
    const fresh = await open(other)
    if (reset) await fresh.getByRole('button', { name: '清除已存设置' }).click()
    else {
      await fresh.getByLabel('每页').selectOption('50')
      await fresh.getByLabel('手续费', { exact: true }).check()
      await save(fresh)
    }
    await expect(fresh).not.toBeVisible()
    await save(stale)
    await stale.getByRole('button', { name: '重新读取' }).click()
    await expect(stale).not.toBeVisible()
    stale = await open(page)
    await expect(stale.getByLabel('每页')).toHaveValue(reset ? '20' : '50')
    await expect(stale.getByLabel('手续费', { exact: true })).toBeChecked({ checked: !reset })
    await stale.getByRole('button', { name: '取消' }).click()
    await expect(page.getByRole('region', { name: '账户详情' })).toContainText('8001001')
  }
})
