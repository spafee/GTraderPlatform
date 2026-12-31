import { expect, test, type Page } from '@playwright/test'
import { login } from './login'

const dialog = (page: Page) => page.locator('.el-dialog:visible')
const drawer = (page: Page) => page.locator('.el-drawer:visible')
const tab = (page: Page, label: string) =>
  page
    .getByRole('navigation', { name: '档案分类', exact: true })
    .getByRole('button', { name: label, exact: true })
    .click()

async function save(page: Page, reason: string, action = '确认保存', editor = false) {
  const form = dialog(page)
  await form.locator('[name=reason]').fill(reason)
  await form.getByRole('button', { name: editor ? '复核配置' : '核对变更' }).click()
  await expect(form).toContainText(reason)
  await form.getByRole('button', { name: action }).click()
  await expect(form).toBeHidden()
}

async function createGroup(page: Page, name: string) {
  await login(page, 'admin')
  await page.goto('/#/directory')
  await tab(page, '账户组')
  await page.getByRole('button', { name: '新增账户组' }).click()
  await dialog(page).locator('[name=groupName]').fill(name)
  await dialog(page).locator('[name=groupKind]').selectOption('机构')
  await save(page, '建立独立模拟组')
  await expect(page.getByRole('row').filter({ hasText: name })).toContainText('机构')
}

test('a custom organization and versioned template open two accounts and retirement requires typed confirmation', async ({
  page,
}) => {
  const suffix = Date.now()
  const group = '核对组' + suffix,
    template = '模板' + suffix,
    id = '0001' + suffix,
    second = '0002' + suffix
  await createGroup(page, group)
  await tab(page, '开户模板')
  await page.getByRole('button', { name: '新增开户模板' }).click()
  const form = dialog(page)
  await form.locator('[name=templateName]').fill(template)
  await form.locator('[name=purpose]').selectOption('交易账户')
  await form.locator('[name=marginRate]').fill('13.000001')
  await save(page, '建立测试模板')
  await page
    .getByRole('row')
    .filter({ hasText: template })
    .getByRole('button', { name: '开户', exact: true })
    .click()
  await form.locator('[name=group]').selectOption(group)
  await form.locator('[name=batchRows]').fill(id + '\t模拟甲\n' + second + '\t模拟乙')
  await save(page, '离线模板开户', '确认开户')
  const details = drawer(page)
  await expect(details).toContainText(id)
  await expect(details).toContainText(template + ' · v1')
  await expect(details).toContainText('13.000001%')
  await details.getByRole('button', { name: '编辑档案' }).click()
  await form.locator('[name=status]').selectOption('已停用')
  await save(page, '模拟账户停用', '确认保存', true)
  await expect(details).toContainText('已停用')
  await details.getByRole('button', { name: '编辑档案' }).click()
  await form.locator('[name=status]').selectOption('已销户')
  await form.locator('[name=reason]').fill('模拟账户销户')
  await form.getByRole('button', { name: '复核配置' }).click()
  const confirm = form.getByRole('button', { name: '确认销户' })
  await expect(confirm).toBeDisabled()
  await form.locator('[name=confirmID]').fill(id)
  await confirm.click()
  await expect(form).toBeHidden()
  await expect(details).toContainText('已销户')
  await expect(details.getByRole('button', { name: '编辑档案' })).toHaveCount(0)
  await page.goto('/#/directory?account=' + second)
  await expect(details).toContainText('模拟乙')
  await expect(details).toContainText('已冻结')
})

test('copying only the legacy draft preserves multiple trader, fund and counter bindings', async ({
  page,
}) => {
  const suffix = Date.now()
  const group = '映射组' + suffix,
    source = '0003' + suffix,
    target = '0004' + suffix
  await createGroup(page, group)
  await tab(page, '账户档案')
  const form = dialog(page),
    details = drawer(page)
  for (const id of [source, target]) {
    await page.getByRole('button', { name: '新增账户', exact: true }).click()
    await form.locator('[name=id]').fill(id)
    await form.locator('[name=name]').fill(id === source ? '资金来源' : '模拟目标')
    await form.locator('[name=group]').selectOption(group)
    if (id === source) {
      await form.locator('[name=level]').selectOption('主账户')
      await form.locator('[name=purpose]').selectOption('资金账户')
      await form.locator('[name=marginRate]').fill('12.345678')
    } else {
      await form.locator('[name=level]').selectOption('子账户')
      await form.locator('#parent-account').fill(source)
      await page.getByRole('option', { name: new RegExp(source) }).click()
      await form.locator('[name=purpose]').selectOption('资金账户')
      await form.locator('[name=purpose]').selectOption('交易账户')
    }
    await save(page, '模拟单户建档', '确认保存', true)
    await expect(details).toContainText(id)
    await expect(details).toContainText(id === source ? '主账户' : '子账户')
    await expect(details).toContainText(id === source ? '资金账户' : '交易账户')
    if (id === source) await page.goto('/#/directory')
  }
  await details.getByRole('button', { name: '账户绑定' }).click()
  await details.getByRole('button', { name: '编辑绑定' }).click()
  await form.locator('[name=traders]').fill('Trade.A Trade.B')
  await form.locator('#funds-accounts').fill(source)
  await page.getByRole('option', { name: new RegExp(source) }).click()
  await form.locator('[name=counters]').fill('C1 00123\nC2 a.123')
  await save(page, '设置多项绑定')
  await expect(details).toContainText('Trade.A、Trade.B')
  await expect(details).toContainText(source)
  await details.getByRole('button', { name: '基础资料' }).click()
  await details.getByRole('button', { name: '复制模拟草稿' }).click()
  await form.locator('#copy-account').fill(source)
  await page.getByRole('option', { name: new RegExp(source) }).click()
  await save(page, '仅复制旧费率草稿')
  await expect(details).toContainText('12.345678%')
  await expect(details).toContainText('交易账户')
  await page.reload()
  await details.getByRole('button', { name: '账户绑定' }).click()
  await expect(details).toContainText('a.123')
  await expect(details).toContainText(source)
})

test('phone reader can inspect simulated terminal history without editing or disconnecting', async ({
  page,
}) => {
  await page.setViewportSize({ width: 390, height: 844 })
  await login(page, 'viewer')
  await page.goto('/#/directory?account=8001001')
  const details = drawer(page)
  await details.getByRole('button', { name: '登录与终端' }).click()
  await expect(details).toContainText('SIM-01')
  await expect(details.getByRole('table', { name: '模拟登录记录' })).toBeVisible()
  await expect(details.getByRole('button', { name: /下线|编辑|禁用终端/ })).toHaveCount(0)
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
})
