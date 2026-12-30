import { expect, test } from '@playwright/test'
import { fresh } from '../src/rates/model'
import { login, firstLoginApi } from './login'
import { createReleaseUser, releasePost } from './settled'

test('switching pricing modes clears incompatible tier and multiplier inputs', async ({ page }) => {
  await login(page, 'admin')
  await page.goto('/#/rates?account=8001002')
  await page.getByRole('button', { name: '新增申请' }).click()
  const dialog = page.getByRole('dialog')
  const pricing = dialog.getByLabel('公司计价方式')
  await pricing.selectOption('multiple')
  await expect(dialog.getByLabel('交易所倍数', { exact: true })).toHaveValue('1')
  await dialog.getByLabel('交易所倍数', { exact: true }).fill('1.3')
  await dialog.getByLabel('类别').selectOption('fee')
  await expect(pricing).toHaveValue('add')
  await expect(dialog.getByLabel('交易所倍数', { exact: true })).toHaveCount(0)
  await dialog.getByRole('button', { name: '添加阶梯' }).click()
  await dialog.getByLabel('阶梯计量周期').selectOption('month')
  await pricing.selectOption('follow')
  await expect(dialog.getByLabel('阶梯计量周期')).toHaveCount(0)
  await expect(dialog.getByLabel('返还 (%)')).toHaveCount(0)
  await pricing.selectOption('absolute')
  await dialog.getByRole('button', { name: '添加阶梯' }).click()
  await expect(dialog.getByLabel('阶梯计量周期')).toHaveValue('fill')
})

test('the plan uses exactly the reviewed two-day tariff preview, separate from a trading receipt', async ({
  page,
  browser,
  baseURL,
}) => {
  test.setTimeout(60000)
  await login(page, 'admin')
  const credentials = await createReleaseUser(page, 'dailyreview', ['rates.read'])
  const day = '2026-12-25'
  const binding = { account: '8001002', contract: 'IF2701', fillPrice: '4142.2' }
  const base = {
    ...fresh('', true),
    target: 'CFFEX',
    instrument: binding.contract,
    start: day,
    percent: '12',
  }
  const reason = '核对当日与下个交易日的实际批准费率'
  const { id } = await releasePost(page.request, 'rates', {
    rules: [
      base,
      { ...base, kind: 'fee', percent: '0.002' },
      { ...base, scope: 'account', target: binding.account, pricing: 'add', percent: '2' },
    ],
    reason,
  })
  const reviewer = await browser.newPage({ baseURL })
  try {
    await firstLoginApi(reviewer.request, credentials)
    await releasePost(reviewer.request, 'rates/' + id + '/review', { decision: 'approved', reason })
    await page.goto('/#/rates?account=8001002')
    const dialog = page.getByRole('dialog')
    await page.getByRole('button', { name: '参数试算' }).click()
    await dialog.getByLabel('合约代码').fill(binding.contract)
    await dialog.getByLabel('交易日').fill(day)
    await dialog.getByLabel('成交价格').fill(binding.fillPrice)
    await dialog.getByLabel('本笔前当日手数').fill('2')
    await dialog.getByLabel('本笔前当月手数').fill('1')
    await dialog.getByRole('button', { name: '开始试算' }).click()
    await expect(dialog).toContainText('不能高于当月累计手数')
    await dialog.getByLabel('本笔前当日手数').fill('0')
    await dialog.getByRole('button', { name: '开始试算' }).click()
    await expect(dialog).toContainText('173972.40 CNY')
    await expect(dialog).toContainText('公司净收入')
    await dialog.getByRole('button', { name: '关闭', exact: true }).click()
    await page.goto('/#/rollover?schedule=1')
    await page.getByLabel('调度市场').selectOption('CFFEX')
    await page.getByRole('button', { name: '申请计划' }).click()
    await expect(dialog).toContainText('CFFEX')
    await dialog.getByLabel('起始交易日').fill(day)
    await expect(dialog).toContainText('仅保存时点')
    await dialog.getByLabel('绑定账户与合约').check()
    await dialog.getByLabel('账户编号').fill(binding.account)
    await dialog.getByLabel('合约代码').fill('UNKNOWN')
    await dialog.getByLabel('首次模拟成交价').fill(binding.fillPrice)
    await dialog.getByLabel('申请原因').fill(reason)
    await dialog.getByRole('button', { name: '核对申请' }).click()
    await expect(dialog).toContainText('请核对正常账户、市场与期货合约归属')
    await expect(dialog.getByRole('button', { name: '确认提交' })).toHaveCount(0)
    await dialog.getByLabel('合约代码').fill(binding.contract)
    await page.setViewportSize({ width: 390, height: 844 })
    const preview = page.waitForResponse((r) => r.url().endsWith('/api/market-schedule/preview'))
    await dialog.getByRole('button', { name: '核对申请' }).click()
    const rates = await (await preview).json()
    const table = dialog.getByRole('table', { name: '当日和下个交易日费率' })
    await expect(table).toContainText(day)
    await expect(table).toContainText('2026-12-28')
    await expect(table).toContainText('173,972.40')
    await expect(dialog).toContainText(rates.current.version)
    await expect(dialog).toContainText(rates.next.version)
    await expect(dialog).toContainText('结算价版本')
    expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
    const submitted = page.waitForRequest((r) => r.url().endsWith('/api/market-schedule/plans'))
    await dialog.getByRole('button', { name: '确认提交' }).click()
    expect((await submitted).postDataJSON()).toMatchObject({ binding, rates })
    const versions = page.getByRole('table', { name: '计划版本' })
    await expect(versions).toContainText('待复核')
    await reviewer.goto('/#/rollover?schedule=1')
    await reviewer.getByLabel('调度市场').selectOption('CFFEX')
    await reviewer
      .getByRole('table', { name: '计划版本' })
      .getByRole('button', { name: '复核', exact: true })
      .click()
    const review = reviewer.getByRole('dialog')
    await expect(review).toContainText(rates.current.version)
    await review.getByLabel('复核意见').fill(reason)
    await review.getByRole('button', { name: '通过计划' }).click()
    await review.getByRole('button', { name: '确认提交' }).click()
    await expect(reviewer.getByRole('table', { name: '计划版本' })).toContainText('已批准')
    await page.getByRole('button', { name: '刷新调度' }).click()
    await expect(versions).toContainText('已批准')
    await expect(page.getByText('已审批费率版本 ' + rates.current.version)).toBeVisible()
    await expect(page.getByRole('button', { name: '人工结算截止' })).toHaveCount(0)
  } finally {
    await reviewer.close()
  }
})
