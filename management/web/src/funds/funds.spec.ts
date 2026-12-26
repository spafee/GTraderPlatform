import { afterEach, it, expect, vi } from 'vitest'
import { DOMWrapper, mount, enableAutoUnmount, flushPromises } from '@vue/test-utils'
import { createPinia } from 'pinia'
import ElementPlus from 'element-plus'
import ApplicationDialog from './ApplicationDialog.vue'
import ReviewDialog from './ReviewDialog.vue'
import { useSession } from '../session'
import {
  amount,
  validateApplication,
  type Currency,
  type Application,
  type Balances,
  type FundRequest,
} from './model'

enableAutoUnmount(afterEach)
afterEach(() => vi.unstubAllGlobals())
const account = '00012345'
const rule: Currency = { code: 'CNY', digits: 2, name: '人民币', rounding: 'half_up' }
const info: Balances = {
  items: [],
  size: 20,
  page: 1,
  total: 0,
  accountVersion: 1,
  status: '正常',
  deposit: true,
  withdraw: false,
  day: '2026-12-25',
}
const draft: Application = {
  account,
  currency: 'CNY',
  amount: '101.00',
  kind: 'deposit',
  reason: '离线复核',
  clientId: 'sim_approval',
}
const request: FundRequest = {
  id: '16',
  kind: 'deposit',
  day: info.day,
  currency: 'CNY',
  amount: '101.00',
  account,
  peer: '',
  peerCurrency: '',
  peerAmount: '0',
  originalId: '',
  reason: draft.reason,
  clientId: draft.clientId,
  state: 'approved',
  applicant: 'alice',
  submittedAt: '2026-12-25T02:00:00Z',
  reviewer: 'bob',
  reviewNote: '通过',
  reviewedAt: '2026-12-25T02:15:00Z',
  fxRate: '',
  fxVersion: 0,
  canReverse: true,
}

it('keeps precision by currency without treating unavailable history as zero', () => {
  expect(amount('999999999999999.12345678')).toBe('999,999,999,999,999.12345678')
  expect(amount('0')).toBe('0')
  expect(amount(null)).toBe('不可用')
  expect(amount('1.0025', true)).toBe('+1.0025')
  expect(amount('-1234.5678')).toBe('-1,234.5678')
  expect(validateApplication(draft, rule, info)).toBe('')
  expect(validateApplication({ ...draft, amount: '0.001' }, rule, info)).toContain('2 位')
  expect(validateApplication({ ...draft, amount: '1e2' }, rule, info)).toContain('非零金额')
  expect(validateApplication({ ...draft, amount: '0.00' }, rule, info)).toContain('非零金额')
  expect(validateApplication({ ...draft, amount: '-1' }, rule, info)).toContain('大于零')
  expect(validateApplication({ ...draft, amount: '-1', kind: 'correction' }, rule, info)).toBe('')
  expect(
    validateApplication(
      { ...draft, kind: 'adjust', currency: 'JPY', amount: '10.00' },
      { ...rule, code: 'JPY', digits: 0 },
      info,
    ),
  ).toContain('0 位')
})

it('blocks missing mandates, frozen accounts, invalid transfers and equal currency conversion', () => {
  expect(validateApplication({ ...draft, kind: 'withdraw' }, rule, info)).toContain('无出金权限')
  expect(validateApplication(draft, rule, { ...info, status: '已冻结' })).toContain('不可办理')
  expect(validateApplication({ ...draft, kind: 'transfer', peer: account }, rule, info)).toContain(
    '不同的收款账户',
  )
  expect(validateApplication({ ...draft, kind: 'allocation', peer: '123456' }, rule, info)).toBe('')
  expect(validateApplication({ ...draft, kind: 'convert', peerCurrency: 'CNY' }, rule, info)).toContain(
    '不同的目标币种',
  )
  expect(validateApplication({ ...draft, kind: 'fee' }, undefined, info)).toContain('规则不可用')
})

it('reverses by original ID only, binds the preview token and freezes resubmission after an unknown outcome', async () => {
  const fetcher = vi
    .fn()
    .mockImplementationOnce(async (_path: string, init: RequestInit) => {
      const body = JSON.parse(String(init.body))
      return Response.json({
        token: 'sim-preview',
        hold: '101.00',
        request: { ...request, ...body, amount: '-101.00' },
      })
    })
    .mockRejectedValueOnce(new Error('offline'))
  vi.stubGlobal('fetch', fetcher)
  const dialog = mount(ApplicationDialog, {
    props: { account, currency: 'CNY', original: request },
    global: { plugins: [ElementPlus] },
  })
  await flushPromises()
  const dom = new DOMWrapper(document.body)
  await dom.get('[name=reason]').setValue('撤销模拟入金')
  await dom.get('form').trigger('submit')
  await flushPromises()
  const [url, init] = fetcher.mock.calls[0]
  expect(url).toBe('/api/funds/preview')
  const payload = JSON.parse(init.body)
  expect(payload).toEqual({
    clientId: expect.stringMatching(/^[A-Za-z0-9_-]{8,64}$/),
    kind: 'reversal',
    originalId: request.id,
    reason: '撤销模拟入金',
  })
  expect(dom.text()).toContain('-101.00 CNY')
  const submit = dom.findAll('button').find((b) => b.text() === '提交申请')!
  await Promise.all([submit.trigger('click'), submit.trigger('click')])
  await flushPromises()
  expect(fetcher).toHaveBeenCalledTimes(2)
  expect(fetcher.mock.calls[1][0]).toBe('/api/funds/requests')
  expect(JSON.parse(fetcher.mock.calls[1][1].body)).toEqual({ ...payload, token: 'sim-preview' })
  expect(dom.text()).toContain('结果未知')
  expect(dom.text()).toContain(payload.clientId)
  expect(dom.text()).not.toContain('提交申请')
  expect(dialog.emitted('saved')).toBeUndefined()
})

it.each(['alice', 'bob'])(
  'prevents self-review and posts only the confirmed decision for %s',
  async (username) => {
    vi.stubGlobal('BroadcastChannel', undefined)
    const fetcher = vi.fn().mockResolvedValueOnce(Response.json({ ...request, state: 'rejected' }))
    vi.stubGlobal('fetch', fetcher)
    const pinia = createPinia()
    useSession(pinia).user = {
      role: 'operator',
      username,
      allAccounts: true,
      permissions: ['accounts.read', 'funds.read', 'review'],
      groups: [],
      accounts: [],
    }
    const dialog = mount(ReviewDialog, {
      props: { item: { ...request, state: 'pending', reviewer: '', reviewNote: '', reviewedAt: '' } },
      global: { plugins: [ElementPlus, pinia] },
    })
    await flushPromises()
    const dom = new DOMWrapper(document.body)
    if (username === 'alice') {
      expect(dom.text()).toContain('本人申请')
      expect(dom.find('input').exists()).toBe(false)
      expect(fetcher).not.toHaveBeenCalled()
      return
    }
    await dom.get('input').setValue('单据有误')
    await dom
      .findAll('button')
      .find((b) => b.text() === '驳回')!
      .trigger('click')
    expect(fetcher).not.toHaveBeenCalled()
    await dom
      .findAll('button')
      .find((b) => b.text() === '确认驳回')!
      .trigger('click')
    await flushPromises()
    expect(fetcher.mock.calls[0][0]).toBe('/api/funds/requests/16/review')
    expect(JSON.parse(fetcher.mock.calls[0][1].body)).toEqual({ decision: 'reject', reason: '单据有误' })
    expect(dialog.emitted('saved')).toHaveLength(1)
  },
)
