import { expect, test, type Page } from '@playwright/test'
import { login } from './login'

const dialog = (page: Page) => page.locator('.el-dialog:visible')
const drawer = (page: Page) => page.locator('.el-drawer:visible')
const tab = (page: Page, label: string) =>
  page
    .getByRole('navigation', { name: '账户分类', exact: true })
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
  await details.getByRole('button', { name: '编辑账户' }).click()
  await form.locator('[name=status]').selectOption('已停用')
  await save(page, '模拟账户停用', '确认保存', true)
  await expect(details).toContainText('已停用')
  await details.getByRole('button', { name: '编辑账户' }).click()
  await form.locator('[name=status]').selectOption('已销户')
  await form.locator('[name=reason]').fill('模拟账户销户')
  await form.getByRole('button', { name: '复核配置' }).click()
  const confirm = form.getByRole('button', { name: '确认销户' })
  await expect(confirm).toBeDisabled()
  await form.locator('[name=confirmID]').fill(id)
  await confirm.click()
  await expect(form).toBeHidden()
  await expect(details).toContainText('已销户')
  await expect(details.getByRole('button', { name: '编辑账户' })).toHaveCount(0)
  await page.goto('/#/directory?account=' + second)
  await expect(details).toContainText('模拟乙')
  await expect(details).toContainText('已冻结')
})

test('copying only the legacy draft preserves trader and parent relationships', async ({ page }) => {
  const suffix = Date.now()
  const group = '映射组' + suffix,
    source = '0003' + suffix,
    target = '0004' + suffix
  await createGroup(page, group)
  await tab(page, '内部账户')
  const form = dialog(page),
    details = drawer(page)
  for (const id of [source, target]) {
    await page.getByRole('button', { name: '新增账户', exact: true }).click()
    await form.locator('[name=id]').fill(id)
    await form.locator('[name=name]').fill(id === source ? '资金来源' : '模拟目标')
    await form.locator('[name=group]').selectOption(group)
    if (id === source) {
      await form.locator('[name=level]').selectOption('主账户')
      await form.locator('[name=marginRate]').fill('12.345678')
    } else {
      await form.locator('[name=level]').selectOption('子账户')
      await form.locator('#parent-account').fill(source)
      await page.getByRole('option', { name: new RegExp(source) }).click()
    }
    await save(page, '模拟单户建档', '确认保存', true)
    await expect(details).toContainText(id)
    await expect(details).toContainText(id === source ? '主账户' : '子账户')
    if (id === source) await page.goto('/#/directory')
  }
  await details.getByRole('button', { name: '交易员与旧关联' }).click()
  await details.getByRole('button', { name: '编辑绑定' }).click()
  await form.locator('[name=traders]').fill('Trade.A Trade.B')
  await save(page, '设置多项绑定')
  await expect(details).toContainText('Trade.A、Trade.B')
  await details.getByRole('button', { name: '基础资料' }).click()
  await details.getByRole('button', { name: '复制模拟草稿' }).click()
  await form.locator('#copy-account').click()
  await page.getByRole('button', { name: '从主子账户树选择' }).click()
  const tree = page.getByRole('dialog', { name: '主子账户树' })
  await tree.getByLabel('搜索账户树').fill(source)
  await tree.getByLabel('搜索账户树').press('Enter')
  await tree.getByRole('button', { name: new RegExp('资金来源.*' + source) }).click()
  await expect(tree).toBeHidden()
  await save(page, '仅复制旧费率草稿')
  await expect(details).toContainText('12.345678%')
  await page.reload()
  await details.getByRole('button', { name: '交易员与旧关联' }).click()
  await expect(details).toContainText('Trade.A、Trade.B')
  await details.getByRole('button', { name: '基础资料' }).click()
  await expect(details).toContainText(source)
  await page.goto('/#/accounts')
  await page.getByRole('button', { name: '主子账户树' }).click()
  await tree.getByLabel('搜索账户树').fill(target)
  await tree.getByRole('button', { name: '查找' }).click()
  await expect(tree.getByRole('button', { name: /仅下级匹配/ })).toBeDisabled()
  await tree.getByRole('button', { name: '展开' + source + '的子账户' }).click()
  await tree.getByRole('button', { name: new RegExp('模拟目标.*' + target) }).click()
  await expect(page.getByRole('region', { name: '账户详情' })).toContainText(target)
  await expect(page).toHaveURL(new RegExp('id=' + target))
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

test('counter identity, market route, child inheritance and account drilldown', async ({ page }) => {
  const suffix = Date.now(),
    group = '路由组' + suffix,
    master = '0005' + suffix,
    child = '0006' + suffix
  await createGroup(page, group)
  await tab(page, '内部账户')
  const form = dialog(page)
  for (const id of [master, child]) {
    await page.getByRole('button', { name: '新增账户', exact: true }).click()
    await form.locator('[name=id]').fill(id)
    await form.locator('[name=name]').fill(id === master ? '测试主户' : '测试子户')
    await form.locator('[name=group]').selectOption(group)
    if (id === child) {
      await form.locator('[name=level]').selectOption('子账户')
      await form.locator('#parent-account').fill(master)
      await page.getByRole('option', { name: new RegExp(master) }).click()
    }
    await save(page, '业务开户', '确认保存', true)
    await expect(drawer(page)).toContainText(id)
    await page.goto('/#/directory')
  }
  await page.locator('aside a[href="#/counter-accounts"]').click()
  await page.getByRole('button', { name: '新增柜台账户' }).click()
  const code = 'T' + suffix
  for (const [key, value] of Object.entries({
    code,
    name: '测试柜台',
    broker: 'B01',
    external: '000' + suffix,
    login: 'TEST',
    trade: 'tcp://trade.example:1001',
    quote: 'tcp://md.example:1002',
    credential: 'alias-test',
  })) {
    await form.locator('[name=' + key + ']').fill(value)
  }
  async function confirm() {
    await form.locator('[name=reason]').fill('离线复核')
    await form.getByRole('button', { name: '复核并保存' }).click()
    await page.locator('.el-message-box').getByRole('button', { name: '确认保存' }).click()
    await expect(form).toBeHidden()
  }
  await confirm()
  await expect(page.getByRole('row').filter({ hasText: code })).toContainText('未连接')
  await page.locator('aside a[href="#/account-links"]').click()
  const row = page.getByRole('row').filter({ hasText: master }).filter({ hasText: '配置路由' })
  await row.getByText('配置路由').click()
  await form.getByText('添加市场').click()
  await form.getByLabel('市场', { exact: true }).selectOption('CFFEX')
  await form.getByLabel('目标柜台').selectOption(code)
  await confirm()
  const sub = page.getByRole('row').filter({ hasText: child })
  await expect(sub).toContainText('CFFEX → ' + code)
  await sub.getByText('查看汇总').click()
  await expect(page.getByRole('table', { name: '主子账户资金汇总' })).toContainText('2 / 2')
  await sub.getByText('调整归属').click()
  await expect(form.locator('[name=level]')).toHaveValue('子账户')
  await page.goto('/#/counter-accounts')
  await page.setViewportSize({ width: 390, height: 844 })
  await expect(page.getByRole('table', { name: '柜台账户' })).toBeVisible()
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(390)
})
