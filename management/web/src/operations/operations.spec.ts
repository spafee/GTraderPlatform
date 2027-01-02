import { createPinia } from 'pinia'
import { afterEach, expect, it, vi } from 'vitest'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import ElementPlus, { ElSelect } from 'element-plus'
import CatalogTable from './CatalogTable.vue'
import RecordLookup from './RecordLookup.vue'
import { catalogs, identity, references, type Fields, type Kind } from './schema'
import { validateRecord } from './validation'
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
    global: { plugins: [ElementPlus, createPinia()], stubs: { RouterLink: true } },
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
    global: { plugins: [ElementPlus, createPinia()] },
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

const examples: Record<Kind, Fields> = {
  region: { code: 'SIM', country: '测试国', area: '测试区', regulator: '模拟监管市场' },
  category: { code: 'FUT', name: '期货' },
  currency: { code: 'JPY', name: '日元', digits: '0', rounding: 'half_even' },
  exchange: { code: 'SHFE', name: '模拟交易所', timezone: 'Asia/Shanghai', region: 'SIM' },
  product: { code: 'AG', name: '白银', market: 'SHFE', currency: 'CNY', category: 'FUT' },
  contract: {
    code: 'AG2703',
    product: 'AG',
    expires: '2027-03-15',
    lasttrade: '2027-03-12',
    multiplier: '15',
    tick: '0.00000001',
  },
  lifecycle: { contract: 'AG2703', day: '2026-12-25', stage: 'suspended', note: '' },
  option: {
    contract: 'AG2703C',
    underlying: 'AG2703',
    strike: '3000.50',
    side: 'call',
    exercise: 'european',
  },
  fx: { base: 'USD', quote: 'CNY', basis: 'settlement', day: '2026-12-25', rate: '7.01234567' },
  rule: {
    contract: 'AG2703',
    day: '2026-12-25',
    minlots: '1',
    maxlots: '2',
    lowerlimit: '9999999999.00000001',
    upperlimit: '9999999999.00000002',
  },
  price: {
    contract: 'AG2703',
    day: '2026-12-25',
    prevclose: '3065',
    prevsettle: '3050.5',
    settlement: '3100',
  },
  mapping: { counter: 'C1', entity: 'contract', internal: 'AG2703', external: 'ag2703' },
  calendar: { market: 'SHFE', day: '2026-12-25', state: 'open', daytype: 'special', note: '' },
  session: {
    market: 'SHFE',
    day: '2026-12-25',
    slot: 'NIGHT',
    phase: 'night',
    startday: '2026-12-24',
    starttime: '21:00',
    endday: '2026-12-25',
    endtime: '02:30',
  },
  productspec: { product: 'AG', multiplier: '15', tick: '1', tradeunit: '千克/手' },
  productsession: {
    market: 'SHFE',
    product: 'AG',
    day: '2026-12-25',
    slot: 'NIGHT',
    arrangement: 'inherit',
    openat: '',
    closeat: '',
  },
  parameter: { market: 'SHFE', setting: 'maxLots', day: '2026-12-25', value: '300' },
}

it.each(Object.keys(examples) as Kind[])(
  'validates %s and requires its fields with stable row identity',
  (kind) => {
    const fields = examples[kind]
    expect(validateRecord(kind, fields)).toBe('')
    expect(catalogs[kind].fields.map((f) => f.id).sort()).toEqual(Object.keys(fields).sort())
    for (const field of catalogs[kind].fields) {
      const empty = { ...fields, [field.id]: '' }
      expect(!!validateRecord(kind, empty)).toBe(!field.optional)
    }
    const previous = { fields, version: 1 }
    expect(identity(kind, previous)).toBe(identity(kind, { fields, version: 2 }))
    const key = catalogs[kind].keys[0]
    expect(identity(kind, previous)).not.toBe(
      identity(kind, { fields: { ...fields, [key]: 'OTHER' }, version: 1 }),
    )
  },
)

it('validates exact prices, currency precision, relationships and overnight intervals before submission', () => {
  expect(validateRecord('rule', { ...examples.rule, upperlimit: '9999999999.00000001' })).toContain(
    '涨停价',
  )
  expect(validateRecord('rule', { ...examples.rule, minlots: '3' })).toContain('最大报单量')
  expect(validateRecord('price', { ...examples.price, settlement: '1e3' })).toContain('当日结算价')
  expect(validateRecord('currency', { ...examples.currency, digits: '9' })).toContain('精度')
  expect(validateRecord('fx', { ...examples.fx, quote: 'USD' })).toContain('相同')
  expect(validateRecord('option', { ...examples.option, underlying: 'AG2703C' })).toContain('相同')
  expect(validateRecord('mapping', { ...examples.mapping, external: 'ag 123' })).toContain('外部代码')
  expect(validateRecord('calendar', { ...examples.calendar, daytype: 'holiday' })).toContain('休市')
  expect(validateRecord('session', { ...examples.session, endday: '2026-12-24' })).toContain('结束时刻')
  expect(validateRecord('session', { ...examples.session, endday: '2026-02-29' })).toContain('有效')
  expect(validateRecord('session', { ...examples.session, endtime: '24:00' })).toContain('分钟')
})

it('switches through every reference category and does not expose write controls to readers', async () => {
  const fetcher = mockRequest().mockImplementation(async () =>
    Response.json({ items: [], total: 0, pageSize: 20 }),
  )
  const ui = mount(Operations, {
    props: { page: 'reference', admin: false },
    global: { plugins: [ElementPlus, createPinia()] },
  })
  await flushPromises()
  for (const kind of references) {
    await ui
      .findAll('nav button')
      .find((b) => b.text() === catalogs[kind].title)!
      .trigger('click')
    await flushPromises()
    expect(ui.get('table').attributes('aria-label')).toBe(catalogs[kind].title)
    expect(fetcher.mock.calls.at(-1)![0]).toContain('/api/ops/' + kind + '?')
    expect(ui.text()).not.toMatch(/新增|编辑|导入|导出/)
  }
})

it('applies exact FX dimensions together, reports missing instead of a prior rate, and resets', async () => {
  const row = { fields: examples.fx, version: 1 }
  const result = () => Response.json({ items: [row], total: 1, pageSize: 20 })
  const fetcher = mockRequest()
    .mockResolvedValueOnce(result())
    .mockResolvedValueOnce(Response.json({ items: [], total: 0, pageSize: 20 }))
    .mockResolvedValueOnce(result())
  const table = mount(CatalogTable, {
    props: { kind: 'fx', admin: false },
    global: { plugins: [ElementPlus, createPinia()] },
  })
  await flushPromises()
  expect(table.text()).toContain('7.01234567')
  await table.get('#fx-base').setValue('usd')
  await table.get('#fx-quote').setValue('CNY')
  await table.get('#fx-day').setValue('2026-12-25')
  table.getComponent(ElSelect).vm.$emit('update:modelValue', 'realtime')
  expect(fetcher).toHaveBeenCalledOnce()
  await table.get('form').trigger('submit')
  await flushPromises()
  const params = new URL(fetcher.mock.calls[1][0], 'http://localhost').searchParams
  expect(Object.fromEntries(params)).toMatchObject({
    base: 'USD',
    quote: 'CNY',
    day: '2026-12-25',
    basis: 'realtime',
  })
  expect(table.text()).toContain('汇率不可用')
  expect(table.text()).not.toContain('7.01234567')
  await table
    .findAll('button')
    .find((b) => b.text() === '重置')!
    .trigger('click')
  await flushPromises()
  expect(table.text()).toContain('7.01234567')
  expect(fetcher.mock.calls[2][0]).toBe('/api/ops/fx?q=&page=1')
})

it('ignores stale lookup results when the mapping switches parent catalog', async () => {
  let release!: (response: Response) => void
  const fetcher = mockRequest()
    .mockReturnValueOnce(
      new Promise<Response>((resolve) => {
        release = resolve
      }),
    )
    .mockResolvedValueOnce(
      Response.json({ items: [{ fields: examples.contract, version: 1 }], total: 1, pageSize: 20 }),
    )
  const field = mount(RecordLookup, {
    props: { id: 'internal', source: 'product', modelValue: '' },
    global: { plugins: [ElementPlus, createPinia()] },
  })
  await field.setProps({ source: 'contract' })
  await flushPromises()
  release(Response.json({ items: [{ fields: examples.product, version: 1 }], total: 1, pageSize: 20 }))
  await flushPromises()
  expect(fetcher.mock.calls[0][1].signal.aborted).toBe(true)
  expect(fetcher.mock.calls[1][0]).toBe('/api/ops/contract?q=')
  expect(document.body.textContent).toContain('AG2703')
  expect(document.body.textContent).not.toContain('白银')
})

it('checks local dates and the selected product schedule mode', () => {
  const f = {
    ...examples.productsession,
    arrangement: 'window',
    openat: '2026-12-24T22:00',
    closeat: '2026-12-25T01:00',
  }
  expect(validateRecord('productsession', f)).toBe('')
  for (const closeat of ['', f.openat, '2026-12-25T24:00', '2026-02-29T22:00'])
    expect(validateRecord('productsession', { ...f, closeat })).toBeTruthy()
  expect(validateRecord('productsession', { ...f, arrangement: 'closed' })).toContain('留空')
})

it('limits trade unit text without rounding the minimum tick', () => {
  expect(
    validateRecord('productspec', { ...examples.productspec, tradeunit: '吨'.repeat(41) }),
  ).toContain('40')
  expect(validateRecord('productspec', { ...examples.productspec, tick: '0.00000001' })).toBe('')
  expect(validateRecord('productspec', { ...examples.productspec, tick: '0.000000001' })).toBeTruthy()
})

it('validates last trading date independently of expiry', () => {
  const c = examples.contract
  for (const lasttrade of ['', c.expires, '2027-03-10'])
    expect(validateRecord('contract', { ...c, lasttrade })).toBe('')
  expect(validateRecord('contract', { ...c, lasttrade: '2027-03-16' })).toContain('不能晚于')
  expect(validateRecord('contract', { ...c, lasttrade: '2027-02-29' })).toContain('有效')
})
