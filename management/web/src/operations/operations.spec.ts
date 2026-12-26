import { afterEach, expect, it, vi } from 'vitest'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import ElementPlus from 'element-plus'
import Operations from './Operations.vue'
import RecordEditor from './RecordEditor.vue'

enableAutoUnmount(afterEach)
afterEach(() => vi.unstubAllGlobals())

function mockRequest() {
  const fetcher = vi.fn()
  vi.stubGlobal('fetch', fetcher)
  return fetcher
}

it('keeps the latest market day even if a prior response arrives last', async () => {
  let release!: (response: Response) => void
  const fetcher = mockRequest()
  fetcher.mockReturnValueOnce(
    new Promise<Response>((resolve) => {
      release = resolve
    }),
  )
  fetcher.mockResolvedValueOnce(
    Response.json({
      day: '2026-12-26',
      frozen: true,
      items: [{ market: 'CFFEX', state: 'closed', riskAlert: null, maxLots: null }],
    }),
  )
  const page = mount(Operations, {
    props: { page: 'settlement', admin: true },
    global: { plugins: [ElementPlus] },
  })
  await page.get('input[type="date"]').setValue('2026-12-26')
  await flushPromises()
  expect(page.text()).toContain('CFFEX')
  release(Response.json({ day: '2026-12-25', items: [{ market: 'OLD' }] }))
  await flushPromises()
  expect(page.text()).toContain('已冻结')
  expect(page.text()).toContain('休市')
  expect(page.text()).not.toContain('OLD')
  expect(page.text()).not.toContain('0%')
  expect(fetcher.mock.calls.every(([_, init]) => !init.body)).toBe(true)
})

it('viewers can inspect but not change reference data', async () => {
  mockRequest().mockResolvedValueOnce(
    Response.json({
      items: [{ fields: { code: 'TEST', name: '测试市场', timezone: 'UTC' }, version: 1 }],
      total: 1,
      pageSize: 20,
    }),
  )
  const page = mount(Operations, {
    props: { page: 'reference', admin: false },
    global: { plugins: [ElementPlus] },
  })
  await flushPromises()
  expect(page.text()).toContain('测试市场')
  expect(page.text()).toContain('只读')
  expect(page.text()).not.toMatch(/新增|编辑/)
})

it('reviews decimal strings, guards duplicate submission and blocks retries on unknown results', async () => {
  const fetcher = mockRequest().mockRejectedValue(new Error('connection interrupted'))
  const record = {
    version: 4,
    fields: { base: 'USD', quote: 'CNY', day: '2026-12-25', rate: '7.01234567' },
  }
  const editor = mount(RecordEditor, {
    props: { kind: 'fx', record },
    global: { plugins: [ElementPlus], stubs: { teleport: true } },
  })
  await flushPromises()
  await editor.get('#ops-rate').setValue('7.01234568')
  await editor.get('#ops-reason').setValue('离线调整')
  await editor.get('form').trigger('submit')
  expect(record.fields.rate).toBe('7.01234567')
  expect(editor.get('del').text()).toBe(record.fields.rate)
  expect(editor.text()).toContain('7.01234568')
  expect(fetcher).not.toHaveBeenCalled()
  const submit = editor.findAll('button').find((button) => button.text() === '确认保存')!
  await Promise.all([submit.trigger('click'), submit.trigger('click')])
  await flushPromises()
  expect(fetcher).toHaveBeenCalledOnce()
  const [path, init] = fetcher.mock.calls[0]
  expect(path).toBe('/api/ops/fx')
  expect(init.method).toBe('PUT')
  expect(JSON.parse(init.body)).toEqual({
    reason: '离线调整',
    version: 4,
    fields: { ...record.fields, rate: '7.01234568' },
  })
  expect(editor.text()).toContain('结果未知')
  expect(editor.text()).not.toContain('确认保存')
  expect(editor.emitted('saved')).toBeUndefined()
})
