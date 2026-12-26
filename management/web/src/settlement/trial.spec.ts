import { afterEach, expect, it, vi } from 'vitest'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import ElementPlus from 'element-plus'
import { createPinia } from 'pinia'
import { createMemoryHistory, createRouter } from 'vue-router'
import { useSession } from '../session'
import {
  allowed,
  initial,
  validate,
  show,
  validSnapshot,
  type Batch,
  type Detail,
  type Input,
  type Options,
  type Statement,
} from './trial'
import { difference, compare } from './trialDiff'
import TrialDialog from './TrialDialog.vue'
import TrialPage from './TrialPage.vue'

enableAutoUnmount(afterEach)
afterEach(() => vi.unstubAllGlobals())
const options: Options = {
  allAccounts: true,
  markets: [{ code: 'CN', name: '中国' }],
  exchanges: [{ code: 'CFFEX', name: '中金所' }],
  groups: ['自营交易'],
}
const input: Input = initial({ day: '2026-12-25', account: '8001001' }, options)
function sample(): Detail {
  const statement: Statement = {
    day: input.day,
    scope: 'account',
    target: input.target,
    source: 'simulation',
    frozen: true,
    cutoff: '9007199254740993',
    asOf: '2026-12-25T15:00:00+08:00',
    checks: [{ name: '范围与截止', status: 'blocked', detail: '局部开仓' }],
    issues: [{ account: '', contract: '', code: 'authority', message: '缺少平台证据' }],
    positions: [
      {
        account: input.target,
        contract: 'IF2701',
        market: 'CFFEX',
        side: '多',
        quantity: '4',
        avgPrice: '4142.15',
        settlement: '4143.00',
        currency: 'CNY',
        priceSource: '资料 v1',
        pnl: '1020.00',
        margin: '',
        marginSource: '',
        multiplier: '300',
      },
    ],
    fills: [],
    books: [],
    summary: {
      accounts: 1,
      orders: 2,
      fills: 0,
      positions: 1,
      pending: 0,
      abnormal: 0,
      differences: 0,
      issues: 1,
      quantity: '4',
      pnl: '1020.00',
      margin: '',
      fee: '',
    },
  }
  const batch: Batch = {
    ...input,
    id: '9007199254740999',
    state: 'approved',
    applicant: 'admin',
    reason: '首次核对',
    submittedAt: '2026-12-25T18:00:00+08:00',
    reviewer: 'reviewer',
    reviewNote: '已核',
    reviewedAt: '2026-12-25T19:00:00+08:00',
    summary: statement.summary,
    frozen: true,
  }
  return { batch, statement }
}
function asUser(username = 'admin', permissions: string[] = []) {
  vi.stubGlobal('BroadcastChannel', undefined)
  const pinia = createPinia()
  useSession(pinia).user = {
    username,
    role: username === 'admin' ? 'admin' : 'operator',
    allAccounts: username === 'admin',
    groups: [],
    accounts: [input.target],
    permissions,
  }
  return pinia
}
it('limits available scopes to whole grants and separates regulatory region from exchange', () => {
  const partial = { ...options, allAccounts: false }
  expect(initial({ account: ['8001001', '8001002'] }, options)).toMatchObject({
    scope: 'account',
    target: '',
  })
  expect(initial({ day: ['2026-12-24', '2026-12-25'] }, options).day).toBe('')
  expect(allowed(partial)).toEqual(['group', 'account'])
  expect(allowed({ ...partial, groups: [] })).toEqual(['account'])
  expect(validate({ ...input, scope: 'system', target: '' }, partial)).toContain('权限')
  expect(validate({ ...input, scope: 'group', target: '自营交易' }, partial)).toBe('')
  expect(validate({ ...input, scope: 'market', target: 'CFFEX' }, options)).toContain('监管市场')
  expect(validate({ ...input, scope: 'exchange', target: 'CFFEX' }, options)).toBe('')
  expect(validate({ ...input, scope: 'market', target: 'CN' }, options)).toBe('')
  expect(validate({ ...input, day: '2026-02-29' }, options)).toContain('交易日')
  expect(validate({ ...input, scope: 'system' }, options)).toContain('全系统')
})
it('requires a matching approved price correction and retains all permissible decimal places', () => {
  const base = sample()
  const correction: Input = {
    ...input,
    kind: 'correction',
    baseId: base.batch.id,
    contract: 'IF2701',
    price: '9999999999.12345678',
  }
  expect(validate(correction, options, base)).toBe('')
  for (const price of ['-1', '0.00000000', '1.000000001', '10000000000', '1e6', '01.1']) {
    expect(validate({ ...correction, price }, options, base)).toContain('试算价')
  }
  expect(validate({ ...correction, kind: 'recalc' }, options, base)).toContain('重算')
  expect(validate({ ...correction, contract: 'IC2701' }, options, base)).toContain('持仓合约')
  expect(validate({ ...correction, target: '8001002' }, options, base)).toContain('同范围')
  base.batch.state = 'pending'
  expect(validate(correction, options, base)).toContain('已批准')
})
it('rejects cross-source, cross-account and unfrozen statement replies', () => {
  const { statement } = sample()
  expect(validSnapshot(statement, input)).toBe(true)
  expect(validSnapshot({ ...statement, target: '8001002' }, input)).toBe(false)
  expect(validSnapshot({ ...statement, source: 'platform' } as unknown as Statement, input)).toBe(false)
  expect(validSnapshot({ ...statement, frozen: false } as unknown as Statement, input)).toBe(false)
  statement.positions[0].account = '8001012'
  expect(validSnapshot(statement, input)).toBe(false)
})
it('uses aligned integer differences without filling missing values or combining scope or currencies', () => {
  expect(show('settlement', '9007199254740993.00000001')).toBe('9,007,199,254,740,993.00000001')
  expect(difference('9007199254740993.00000001', '9007199254740993')).toBe('-0.00000001')
  expect(difference('-0.05', '0.0500')).toBe('+0.1000')
  expect(difference('', '0')).toBe('不可用')
  const a = sample().statement,
    b = sample().statement
  b.positions[0].settlement = '4143.2'
  b.positions[0].margin = '0.00'
  const changes = compare(a, b)
  expect(changes).toHaveLength(2)
  expect(changes[0]).toMatchObject({ field: '试算结算价', change: '+0.20' })
  expect(changes[1]).toMatchObject({ before: '不可用', after: '0.00', change: '不可用' })
  b.positions[0].currency = 'USD'
  expect(compare(a, b).every((item) => ['不可用', '—'].includes(item.change))).toBe(true)
  expect(() => compare(a, { ...b, day: '2026-12-24' })).toThrow()
})
it('does not pair unrelated fee issues when one of several fills is corrected', () => {
  const a = sample().statement
  const issue = { account: input.target, contract: 'IF2701', code: 'fee', message: 'F1 缺少费率' }
  a.issues = [issue, { ...issue, message: 'F2 缺少费率' }]
  const b = { ...a, issues: [a.issues[1]] }
  expect(compare(a, b)).toEqual([expect.objectContaining({ before: 'F1 缺少费率', after: '不可用' })])
})
it('guards double submits and blocks a blind retry after an unknown write result', async () => {
  const request = vi.fn().mockRejectedValue(new Error('disconnected'))
  vi.stubGlobal('fetch', request)
  const wrapper = mount(TrialDialog, {
    props: {
      context: {
        mode: 'preview',
        preview: { statement: sample().statement, token: 'preview-v1' },
        input,
      },
    },
    global: { plugins: [asUser(), ElementPlus], stubs: { teleport: true, RouterLink: true } },
  })
  await flushPromises()
  const button = (label: string) => wrapper.findAll('button').find((b) => b.text() === label)!
  await wrapper.get('[aria-label="试算原因"]').setValue('核对试算差异')
  await button('提交复核').trigger('click')
  expect(request).not.toHaveBeenCalled()
  const save = button('确认提交复核')
  await Promise.all([save.trigger('click'), save.trigger('click')])
  await flushPromises()
  expect(request).toHaveBeenCalledOnce()
  expect(JSON.parse(request.mock.calls[0][1].body)).toEqual({
    ...input,
    reason: '核对试算差异',
    token: 'preview-v1',
  })
  expect(wrapper.text()).toContain('结果未知')
  expect(wrapper.text()).not.toContain('确认提交复核')
  expect(wrapper.emitted('saved')).toBeUndefined()
})
it.each(['admin', 'reviewer', 'reader'])(
  'checks independent review for %s using the latest stored batch',
  async (name) => {
    const detail = sample()
    Object.assign(detail.batch, { state: 'pending', reviewer: '', reviewNote: '', reviewedAt: '' })
    const request = vi
      .fn()
      .mockResolvedValueOnce(Response.json(detail))
      .mockResolvedValueOnce(Response.json({ ...detail.batch, state: 'approved', reviewer: 'reviewer' }))
    vi.stubGlobal('fetch', request)
    const wrapper = mount(TrialDialog, {
      props: { context: { mode: 'saved', batch: detail.batch } },
      global: {
        plugins: [asUser(name, name === 'reviewer' ? ['review'] : []), ElementPlus],
        stubs: { teleport: true, RouterLink: true },
      },
    })
    await flushPromises()
    const button = (label: string) => wrapper.findAll('button').find((b) => b.text() === label)
    if (name === 'reviewer') {
      await wrapper.get('[aria-label="复核意见"]').setValue('保留冻结')
      await button('批准')!.trigger('click')
      expect(request).toHaveBeenCalledOnce()
      await button('确认批准')!.trigger('click')
      await flushPromises()
      expect(request.mock.calls[1][0]).toBe('/api/settlements/' + detail.batch.id + '/review')
      expect(JSON.parse(request.mock.calls[1][1].body)).toEqual({
        decision: 'approve',
        reason: '保留冻结',
      })
      expect(wrapper.emitted('saved')?.[0]?.[0]).toMatchObject({ state: 'approved', frozen: true })
    } else {
      expect(button('批准')).toBeUndefined()
      expect(request).toHaveBeenCalledOnce()
    }
    expect(!!button('导出试算单')).toBe(name === 'admin')
  },
)
it('discards a superseded preview and clears the target when scope changes', async () => {
  const router = createRouter({
    history: createMemoryHistory(),
    routes: [{ path: '/trial', component: TrialPage }],
  })
  await router.push('/trial?account=8001001')
  let resolvePreview!: (response: Response) => void
  const requests = vi.fn(async (path: string) => {
    if (path.endsWith('/options')) return Response.json(options)
    if (path.endsWith('/preview'))
      return new Promise<Response>((resolve) => {
        resolvePreview = resolve
      })
    return Response.json({ items: [], total: 0 })
  })
  vi.stubGlobal('fetch', requests)
  const page = mount(TrialPage, {
    global: { plugins: [router, asUser(), ElementPlus] },
  })
  await flushPromises()
  await page.get('form').trigger('submit')
  await page.get('[aria-label="试算范围"]').setValue('exchange')
  expect((page.get('[aria-label="试算目标"]').element as HTMLSelectElement).value).toBe('')
  resolvePreview(Response.json({ statement: sample().statement, token: 'late' }))
  await flushPromises()
  expect(page.text()).not.toContain('试算预览')
})
