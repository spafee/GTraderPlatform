import { readFile, writeFile } from 'node:fs/promises'
import { join } from 'node:path'
import { test, expect } from '@playwright/test'
import { login } from './login'

test('only admins can open the configured read-only UAT batch', async ({ page }) => {
  await login(page, 'viewer')
  await page.goto('/#/trading')
  await expect(page.getByRole('heading', { name: '交易查询' })).toBeVisible()
  const entry = page.getByRole('button', { name: 'UAT 报撤核对' })
  await expect(entry).toHaveCount(0)
  expect((await page.request.get('/api/uat/orders')).status()).toBe(403)
})

test('admin sees no entry by default and can inspect a pinned batch when enabled', async ({ page }) => {
  await login(page, 'admin')
  await page.goto('/#/trading')
  await expect(page.getByRole('heading', { name: '交易查询' })).toBeVisible()
  const entry = page.getByRole('button', { name: 'UAT 报撤核对' })
  const run = process.env.MANAGER_UAT_RUN
  if (!run) {
    await expect(entry).toHaveCount(0)
    expect((await page.request.get('/api/uat/orders')).status()).toBe(404)
    return
  }
  const response = page.waitForResponse((r) => r.url().endsWith('/api/uat/orders'))
  await entry.click()
  const body = await (await response).json()
  const source = process.env.MANAGER_UAT_SOURCE || 'offline'
  expect(body).toMatchObject({ run, source, signed: false, readOnly: true })
  const dialog = page.getByRole('dialog', { name: 'UAT 报撤核对' })
  await expect(dialog).toContainText('未签名')
  await expect(dialog).toContainText(run)
  if (source === 'qt-replay') {
    const sync = process.env.MANAGER_QT_TEST_DIR
    const evidence = process.env.MANAGER_QT_TEST_EVIDENCE
    const vendor = process.env.MANAGER_UAT_VENDOR!
    if (!sync || !evidence) throw new Error('Qt replay fixture required')
    const table = dialog.getByRole('table', { name: vendor + ' 三方记录' })
    await expect(dialog).toContainText('Qt 历史回放')
    await expect(dialog).toContainText('等待回放')
    const sources = ['client', 'platform', 'counter']
    const files = await Promise.all(
      sources.map(async (src) => (await readFile(join(evidence, src + '.tsv'), 'utf8')).split('\n')),
    )
    const resume = (step: string) => writeFile(join(sync, step + '.go'), '', { flag: 'wx' })
    for (const stage of ['WORKING', 'CANCELED']) {
      const update = page.waitForResponse(
        async (r) => r.url().endsWith('/api/uat/orders') && r.ok() && (await r.json()).stage === stage,
      )
      await resume(stage === 'WORKING' ? 'ready' : 'working')
      const report = await (await update).json()
      expect(report).toMatchObject({ source, run, readOnly: true, signed: false })
      expect(Object.keys(report.orders)).toEqual([vendor])
      const records = report.orders[vendor]
      expect(records).toHaveLength(3)
      for (const [i, record] of records.entries()) {
        const line = (e: typeof record.working) =>
          [
            e.source,
            e.run,
            e.vendor,
            e.day,
            e.symbol,
            e.ref,
            e.sys,
            e.side,
            e.priceTicks,
            e.lots,
            e.state,
            e.filled,
          ].join('\t')
        expect(line(record.working)).toBe(files[i][1])
        if (stage === 'CANCELED') expect(line(record.canceled)).toBe(files[i][2])
        else expect(record.canceled.state).toBe('')
      }
      await expect(dialog).toContainText(stage === 'WORKING' ? '当时已报' : '1 笔已撤')
      await expect(dialog).not.toContainText('实时')
      await expect(table.locator('tbody tr')).toHaveCount(3)
      expect(await dialog.locator('code').textContent()).toBe(records[0].working.sys)
      await dialog.screenshot({ path: join(sync, 'admin-' + stage + '.png') })
    }
    await resume('canceled')
    await expect(dialog.getByRole('alert')).toContainText('不可用')
    await expect(table).toHaveCount(0)
    return
  }
  if (source === 'qt') {
    // Only the explicit offline Qt test harness accepts these local barriers.
    const sync = process.env.MANAGER_QT_TEST_DIR
    if (!sync || run !== 'qt-check') throw new Error('Qt fixture required')
    const resume = (step: string) => writeFile(join(sync, step + '.go'), '', { flag: 'wx' })
    const vendor = process.env.MANAGER_UAT_VENDOR!
    const table = dialog.getByRole('table', { name: vendor + ' 三方记录' })
    await expect(dialog).toContainText('等待 Qt 报单')
    await resume('ready')
    await expect(dialog).toContainText('已报 · 排队中')
    await expect(table.locator('tbody tr')).toHaveCount(3)
    await expect(table.getByText('尚无撤单回报')).toHaveCount(3)
    const sys = vendor === 'TAP' ? 'T042' : 'C042'
    await expect(dialog.locator('code')).toHaveText(sys)
    await expect(dialog).toContainText('000042')
    await dialog.screenshot({ path: test.info().outputPath('working.png') })
    await resume('working')
    await expect(dialog).toContainText('1 笔已撤')
    await expect(table.locator('tbody tr').filter({ hasText: 'CANCELED' })).toHaveCount(3)
    await expect(dialog.locator('code')).toHaveText(sys)
    await expect(dialog).toContainText('000042')
    await dialog.screenshot({ path: test.info().outputPath('canceled.png') })
    await resume('canceled')
    await expect(dialog.getByRole('alert')).toContainText('不可用')
    await expect(table).toHaveCount(0)
    return
  }
  await expect(dialog).toContainText(source === 'offline' ? '离线模拟' : '外部模拟站点')
  const vendors = source === 'offline' ? ['CTP', 'TAP'] : [process.env.MANAGER_UAT_VENDOR!]
  expect(Object.keys(body.orders)).toEqual(vendors)
  for (const vendor of vendors) {
    const table = dialog.getByRole('table', { name: vendor + ' 三方记录' })
    const section = dialog
      .locator('section')
      .filter({ has: page.getByRole('table', { name: vendor + ' 三方记录' }) })
    const { symbol, ref, sys, priceTicks } = body.orders[vendor][0].working
    for (const value of [symbol, ref, priceTicks]) await expect(section).toContainText(value)
    expect(await section.locator('code').textContent()).toBe(sys)
    await expect(table.locator('tbody tr')).toHaveCount(3)
    for (const { working, canceled } of body.orders[vendor]) {
      const row = table.getByRole('row').filter({ hasText: working.source + '.tsv' })
      await expect(row).toContainText('WORKING 第 ' + working.line + ' 行')
      await expect(row).toContainText('CANCELED 第 ' + canceled.line + ' 行')
    }
  }
  await dialog.screenshot({ path: test.info().outputPath('orders.png') })
  await page.setViewportSize({ width: 375, height: 780 })
  expect(await dialog.evaluate((e) => e.scrollWidth <= e.clientWidth)).toBe(true)
  await page.keyboard.press('Escape')
  await expect(dialog).toHaveCount(0)
})
