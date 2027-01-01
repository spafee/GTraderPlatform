import { afterEach, expect, it, vi } from 'vitest'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import { ElButton, ElDialog } from 'element-plus'
import UatOrders from './UatOrders.vue'

enableAutoUnmount(afterEach)
afterEach(() => vi.unstubAllGlobals())

const working = {
  day: '20261230',
  symbol: 'rb2705',
  ref: '000000000042',
  sys: '           A00000042',
  side: 'BUY',
  priceTicks: '9223372036854775807',
  lots: '1',
  filled: '0',
  state: 'WORKING',
  line: 2,
}
const records = ['client', 'platform', 'counter'].map((source) => ({
  working: { ...working, source },
  canceled: { ...working, source, state: 'CANCELED', line: 3 },
}))
const report = {
  source: 'simulator',
  signed: false,
  readOnly: true,
  run: 'single-route',
  checkedAt: '2026-12-30T02:00:00Z',
  orders: { CTP: records },
}

function page() {
  return mount(UatOrders, {
    global: { components: { ElButton, ElDialog }, stubs: { teleport: true } },
  })
}

it('reads on demand, preserves identifiers and removes stale data after a failed recheck', async () => {
  const fetch = vi
    .fn()
    .mockResolvedValueOnce(Response.json(report))
    .mockResolvedValueOnce(Response.json({ error: 'sys 不一致' }, { status: 409 }))
  vi.stubGlobal('fetch', fetch)
  const wrapper = page()
  expect(fetch).not.toHaveBeenCalled()
  await wrapper.get('button').trigger('click')
  await flushPromises()
  expect(fetch).toHaveBeenCalledWith('/api/uat/orders', expect.objectContaining({ cache: 'no-store' }))
  const view = wrapper.get('[role="dialog"]')
  for (const value of [
    '外部模拟站点',
    '未签名',
    '正式入账',
    'single-route',
    '1 笔已撤',
    working.ref,
    working.priceTicks,
    '2026-12-30 10:00:00',
    'WORKING',
    'CANCELED',
  ])
    expect(view.text()).toContain(value)
  expect(view.text()).not.toContain('TAP')
  expect(view.get('code').element.textContent).toBe(working.sys)
  expect(view.findAll('tbody tr')).toHaveLength(3)
  await view
    .findAll('button')
    .find((button) => button.text() === '重新核对')!
    .trigger('click')
  await flushPromises()
  expect(view.get('[role="alert"]').text()).toContain('sys 不一致')
  expect(view.text()).not.toContain('三方记录一致')
  expect(view.find('table').exists()).toBe(false)
})

it('aborts a pending read and discards the old batch when closed and reopened', async () => {
  let release!: (result: Response) => void
  const fetch = vi
    .fn()
    .mockImplementationOnce(
      () =>
        new Promise((resolve) => {
          release = resolve
        }),
    )
    .mockResolvedValueOnce(
      Response.json({
        ...report,
        run: 'new-run',
        source: 'offline',
        orders: { CTP: records, TAP: records },
      }),
    )
  vi.stubGlobal('fetch', fetch)
  const wrapper = page()
  await wrapper.get('button').trigger('click')
  await flushPromises()
  expect(wrapper.text()).toContain('正在读取')
  wrapper.getComponent(ElDialog).vm.$emit('update:modelValue', false)
  await flushPromises()
  expect(fetch.mock.calls[0][1].signal.aborted).toBe(true)
  await wrapper.get('button').trigger('click')
  await flushPromises()
  release(Response.json(report))
  await flushPromises()
  expect(wrapper.text()).toContain('离线模拟')
  expect(wrapper.text()).toContain('2 笔已撤')
  expect(wrapper.text()).toContain('new-run')
  expect(wrapper.text()).not.toContain('single-route')
})

it('polls the open Qt order, distinguishes a pending cancel and clears a lost feed', async () => {
  vi.useFakeTimers({ toFake: ['setTimeout', 'clearTimeout'] })
  try {
    const active = records.map(({ working }) => ({ working, canceled: {} }))
    const qt = (stage: string, rows: unknown) =>
      Response.json({ ...report, source: 'qt', stage, orders: { TAP: rows } })
    const fetch = vi
      .fn()
      .mockResolvedValueOnce(qt('WORKING', active))
      .mockResolvedValueOnce(qt('CANCELING', active))
      .mockResolvedValueOnce(qt('CANCELED', records))
      .mockResolvedValueOnce(Response.json({ error: '连接中断' }, { status: 409 }))
    vi.stubGlobal('fetch', fetch)
    const wrapper = page()
    await wrapper.get('button').trigger('click')
    await flushPromises()
    for (const status of ['已报 · 排队中', '撤单待确认', '1 笔已撤']) {
      expect(wrapper.text()).toContain(status)
      expect(wrapper.text()).toContain(working.ref)
      if (status !== '1 笔已撤') expect(wrapper.text()).not.toContain('CANCELED')
      await vi.advanceTimersByTimeAsync(500)
      await flushPromises()
    }
    expect(wrapper.text()).toContain('连接中断')
    expect(wrapper.find('table').exists()).toBe(false)
    await vi.advanceTimersByTimeAsync(1000)
    expect(fetch).toHaveBeenCalledTimes(4)
  } finally {
    vi.useRealTimers()
  }
})

it.each([
  ['qt-simulator', 'Qt 外部模拟站点', '实时'],
  ['qt-replay', 'Qt 历史回放', '回放'],
])('keeps the declared origin visible throughout %s', async (source, label, marker) => {
  vi.useFakeTimers()
  try {
    const fetch = vi
      .fn()
      .mockResolvedValueOnce(Response.json({ ...report, source, stage: 'WAITING', orders: {} }))
      .mockResolvedValueOnce(Response.json({ ...report, source, stage: 'CANCELED' }))
    vi.stubGlobal('fetch', fetch)
    const wrapper = page()
    await wrapper.get('button').trigger('click')
    await flushPromises()
    expect(wrapper.text()).toContain(label)
    await vi.advanceTimersByTimeAsync(500)
    await flushPromises()
    expect(wrapper.text()).toContain(working.ref)
    expect(wrapper.get('tbody').text()).toContain(marker)
    if (source === 'qt-replay') expect(wrapper.text()).not.toContain('实时')
  } finally {
    vi.useRealTimers()
  }
})

it('distinguishes Qt startup from a ready order desk before a TAP block', async () => {
  vi.useFakeTimers({ toFake: ['setTimeout', 'clearTimeout'] })
  try {
    const frame = (stage: string) => Response.json({ ...report, source: 'qt', stage, orders: {} })
    const fetch = vi.fn().mockResolvedValueOnce(frame('STARTING')).mockResolvedValueOnce(frame('BLOCKED'))
    vi.stubGlobal('fetch', fetch)
    const wrapper = page()
    await wrapper.get('button').trigger('click')
    await flushPromises()
    expect(wrapper.text()).toContain('等待平台登录')
    expect(wrapper.text()).not.toContain('等待 Qt 报单')
    expect(wrapper.text()).not.toContain('已撤')
    await vi.advanceTimersByTimeAsync(500)
    await flushPromises()
    expect(wrapper.text()).toContain('未预占，禁止报单')
    expect(wrapper.text()).not.toContain('等待平台登录')
    expect(wrapper.find('table').exists()).toBe(false)
    wrapper.unmount()
  } finally {
    vi.useRealTimers()
  }
})
