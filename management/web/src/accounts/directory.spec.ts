import { afterEach, expect, it, vi } from 'vitest'
import { DOMWrapper, enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import ElementPlus from 'element-plus'
import { createPinia } from 'pinia'
import ProfileDetails from './ProfileDetails.vue'
import type { Account } from '../types'
import DirectoryDialog from './DirectoryDialog.vue'
import { useDirectoryChange } from './useDirectoryChange'
import {
  batchRows,
  bindingDraft,
  defaultDraft,
  statusChoices,
  type Directory,
  type Profile,
  type Template,
} from './directory'

enableAutoUnmount(afterEach)
afterEach(() => vi.unstubAllGlobals())

const template: Template = {
  name: '资金模板',
  type: '模拟',
  level: '独立账户',
  purpose: '资金账户',
  status: '已冻结',
  version: 5,
  ...defaultDraft,
}
const directory: Directory = {
  groups: [{ name: '核对组', kind: '交易团队', parent: '', version: 7 }],
  templates: [template],
  canManage: true,
}
const account: Account = {
  ...template,
  name: '模拟户',
  id: '000900719925474097',
  group: '核对组',
  parent: '',
  template: '',
  templateVersion: 0,
  version: 3,
  equity: '0',
  held: '0',
  frozenMargin: '0',
  frozenFee: '0',
  margin: '0',
  available: '0',
  pnl: '0',
  fee: '0',
  risk: null,
}
const profile: Profile = {
  account,
  bindingsLocked: false,
  bindings: { traders: ['TraderA'], funds: [], counters: [] },
  events: [],
  terminals: [],
}

it('limits irreversible lifecycle transitions and preserves hidden relationships', () => {
  expect(statusChoices(null)).not.toContain('已停用')
  expect(statusChoices(account)).not.toContain('已销户')
  expect(statusChoices({ ...account, status: '已停用' })).toEqual(['已停用', '已冻结', '已销户'])
  expect(statusChoices({ ...account, status: '已停用', parentHidden: true })).not.toContain('已销户')
  expect(statusChoices({ ...account, status: '已销户' })).toEqual(['已销户'])
})

it('retains leading zeros in spreadsheet rows and rejects partial or duplicate batches', () => {
  expect(batchRows('000900719925474099\t账户 A\r\n000001 账户 B', '核对组', '111111')).toEqual([
    { id: '000900719925474099', name: '账户 A', group: '核对组', parent: '111111' },
    { id: '000001', name: '账户 B', group: '核对组', parent: '111111' },
  ])
  expect(() => batchRows('000001 A\n000001 B', '组', '')).toThrow('重复')
  expect(() => batchRows('000001 A\n123 B', '组', '')).toThrow('第 2 行')
  expect(() => batchRows(Array(101).fill('111111 A').join('\n'), '组', '')).toThrow('100')
})

it('keeps the template revision and the selected parent during batch review', () => {
  const child: Template = { ...template, level: '子账户' }
  const editor = useDirectoryChange(
    { kind: 'batch', template: child },
    { ...directory, templates: [child] },
  )
  editor.reason.value = '离线开户'
  editor.batch.group = '核对组'
  editor.batch.text = '000001 子户'
  expect(() => editor.preview()).toThrow('主账户')
  editor.batch.parent = '111111'
  expect(editor.preview().rows).toContainEqual(
    expect.objectContaining({ label: '旧用途', after: '资金账户' }),
  )
  expect(editor.preview().payload).toEqual({
    template: '资金模板',
    templateVersion: 5,
    reason: '离线开户',
    items: [{ id: '000001', name: '子户', group: '核对组', parent: '111111' }],
  })
})

it('validates each binding and refuses to overwrite partially visible funds', () => {
  const links = bindingDraft('T1,T2', ['0000001'], 'CT 000123\nSIM a.B')
  expect(links.counters).toEqual([
    { counter: 'CT', external: '000123' },
    { counter: 'SIM', external: 'a.B' },
  ])
  expect(() => bindingDraft('T1 T1', [], '')).toThrow('重复')
  expect(() => bindingDraft('', [], 'C1 a b')).toThrow('第 1 行')
  const editor = useDirectoryChange(
    { kind: 'bindings', profile: { ...profile, bindingsLocked: true } },
    directory,
  )
  editor.reason.value = '模拟操作'
  editor.traders.value = ''
  expect(() => editor.preview()).toThrow('可见范围')
  expect(profile.bindings.traders).toEqual(['TraderA'])
})

it('copies only references and both versions, with no balances or entitlements in the request', () => {
  const editor = useDirectoryChange({ kind: 'copy', account }, directory)
  editor.reason.value = '调整草稿'
  editor.sourceID.value = '123456'
  editor.source.value = { ...account, id: '123456', version: 6, marginRate: '12.345678' }
  const change = editor.preview()
  expect(change.rows.some((r) => r.after === '12.345678%' && r.before === '14%')).toBe(true)
  expect(change.payload).toEqual({ source: '123456', sourceVersion: 6, version: 3, reason: '调整草稿' })
  editor.sourceID.value = ''
  expect(() => editor.preview()).toThrow('来源账户')
})

it('revoke requires review, sends exactly once and blocks retries after a version conflict', async () => {
  const fetcher = vi.fn().mockResolvedValueOnce(Response.json({ error: '版本冲突' }, { status: 409 }))
  vi.stubGlobal('fetch', fetcher)
  const terminal = {
    id: 'SIM-01',
    name: '模拟终端',
    enabled: true,
    online: true,
    lastLogin: '2026-01-10T07:00:00Z',
  }
  const editor = mount(DirectoryDialog, {
    props: {
      action: { kind: 'terminal', terminal, account, action: 'revoke' },
      directory,
      allowedGroups: ['核对组'],
    },
    global: { plugins: [ElementPlus] },
  })
  await flushPromises()
  const dom = new DOMWrapper(document.body)
  await dom.get('input[name=reason]').setValue('模拟下线')
  await dom.get('form').trigger('submit')
  expect(dom.text()).toContain('结束当前登录')
  expect(fetcher).not.toHaveBeenCalled()
  const save = dom.findAll('button').find((b) => b.text() === '确认保存')!
  await Promise.all([save.trigger('click'), save.trigger('click')])
  await flushPromises()
  expect(fetcher).toHaveBeenCalledOnce()
  const [path, init] = fetcher.mock.calls[0]
  expect(path).toBe('/api/accounts/' + account.id + '/terminals')
  expect(JSON.parse(init.body)).toEqual({
    terminal: 'SIM-01',
    action: 'revoke',
    version: 3,
    reason: '模拟下线',
  })
  expect(dom.text()).toContain('版本冲突')
  expect(dom.text()).not.toContain('确认保存')
  expect(editor.emitted('saved')).toBeUndefined()
})

it('shows editing after directory permissions load but keeps partially hidden bindings locked', async () => {
  vi.stubGlobal('BroadcastChannel', undefined)
  const sheet = mount(ProfileDetails, {
    props: { profile: { ...profile, bindingsLocked: true }, tab: '交易员与旧关联', writable: false },
    global: { plugins: [ElementPlus, createPinia()], stubs: { RouterLink: true } },
  })
  expect(sheet.text()).not.toContain('编辑账户')
  await sheet.setProps({ writable: true })
  expect(sheet.text()).toContain('编辑账户')
  expect(sheet.text()).toContain('部分资金账户超出可见范围')
  expect(sheet.text()).not.toContain('编辑绑定')
})
