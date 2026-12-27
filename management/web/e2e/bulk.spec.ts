import { expect, test } from '@playwright/test'
import { login } from './login'
import { readFile } from 'node:fs/promises'

test('CSV review, Excel round trip and a version-preserving restore', async ({ page }) => {
  await login(page, 'admin')
  await page.getByRole('link', { name: '基础数据', exact: true }).click()
  const code = 'BK' + Date.now()
  const row = page.getByRole('table', { name: '交易所' }).getByRole('row').filter({ hasText: code })
  const dialog = page.getByRole('dialog')
  const search = page.getByRole('textbox', { name: '查询资料' })
  await search.fill(code)
  await search.press('Enter')
  await expect(page.getByText('没有匹配的记录')).toBeVisible()
  async function upload(name: string, version: number) {
    await page.getByRole('button', { name: '导入', exact: true }).click()
    const csv = 'code,name,timezone,region,version\n' + [code, name, 'UTC', 'UNKNOWN', version].join(',')
    await dialog
      .locator('input[type=file]')
      .setInputFiles({ name: 'data.csv', mimeType: 'text/csv', buffer: Buffer.from(csv) })
    await dialog.getByRole('button', { name: '预览差异' }).click()
    await expect(dialog.getByRole('table', { name: '导入差异' })).toContainText(name)
    if (version === 0) await expect(row).toHaveCount(0)
    else await expect(row).toContainText('模拟市场甲')
    const save = dialog.getByRole('button', { name: '确认导入' })
    await expect(save).toBeDisabled()
    await dialog.getByRole('textbox', { name: '导入原因' }).fill('离线资料核对')
    await save.click()
    await expect(dialog).toHaveCount(0)
    await expect(row).toContainText(name)
    await expect(row).toContainText('v' + (version + 1))
  }
  await upload('模拟市场甲', 0)
  await upload('模拟市场乙', 1)
  await page.getByRole('button', { name: '导出', exact: true }).click()
  await expect(dialog).toContainText(code)
  const downloaded = page.waitForEvent('download')
  await dialog.getByRole('button', { name: '导出 Excel' }).click()
  const file = await downloaded
  expect(file.suggestedFilename()).toBe('exchange.xlsx')
  await page.getByRole('button', { name: '导入', exact: true }).click()
  await dialog.locator('input[type=file]').setInputFiles({
    name: 'data.xlsx',
    mimeType: 'application/vnd.openxmlformats-officedocument.spreadsheetml.sheet',
    buffer: await readFile(await file.path()),
  })
  await dialog.getByRole('button', { name: '预览差异' }).click()
  await expect(dialog).toContainText('未变 1')
  await expect(dialog.getByRole('button', { name: '确认导入' })).toBeDisabled()
  await dialog.getByRole('button', { name: '取消' }).click()
  await row.getByRole('button', { name: '版本', exact: true }).click()
  await dialog.getByText('选择要恢复的历史版本', { exact: true }).click()
  await page.getByRole('option', { name: /v1/ }).click()
  await expect(dialog).toContainText('模拟市场甲')
  await expect(dialog).toContainText('模拟市场乙')
  await dialog.getByRole('textbox', { name: '恢复原因' }).fill('恢复原名')
  await dialog.getByRole('button', { name: '确认恢复' }).click()
  await expect(dialog).toHaveCount(0)
  await expect(row).toContainText('模拟市场甲')
  await expect(row).toContainText('v3')
})
