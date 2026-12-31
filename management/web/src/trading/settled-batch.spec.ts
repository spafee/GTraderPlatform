import { afterEach, it, vi, expect } from 'vitest'
import { enableAutoUnmount, mount, flushPromises } from '@vue/test-utils'
import SettledBatch from './SettledBatch.vue'
enableAutoUnmount(afterEach)
afterEach(() => {
  vi.useRealTimers()
  vi.unstubAllGlobals()
})

const props = { hosts: ['a', 'b'], host: 'a', page: 'funds' }
const verified = {
  host: 'a',
  run: 'run-a',
  state: 'verified',
  updated: '2026-12-30T02:00:00Z',
  settlement: {
    day: '20261230',
    consumer: 'consumer-1',
    generation: '17',
    rows: 42,
    orders: 3,
    fills: 3,
    accounts: [
      {
        account: 'A31',
        currency: 'CNY',
        decimals: 2,
        opening: '9007199254740993',
        balance: '1234',
        available: '345',
        margin: '889',
        fee: '0',
        turnover: '2345',
        lots: '9',
      },
    ],
    positions: [{ account: 'A31', venue: 'SHFE', instrument: 'ag2701', lots: '-9' }],
  },
}

it('keeps the independent run, exact minor units, signed positions and receipt distinct across pages', async () => {
  const fetch = vi.fn().mockResolvedValueOnce(Response.json(verified))
  vi.stubGlobal('fetch', fetch)
  const wrapper = mount(SettledBatch, { props })
  await flushPromises()
  expect(fetch.mock.calls[0][0]).toBe('/api/monitor/settled-batch?host=a')
  expect(wrapper.text()).toContain('run-a')
  expect(wrapper.get('table').text()).toContain('9,007,199,254,740,993')
  expect(wrapper.text()).not.toContain('ag2701')
  await wrapper.setProps({ page: 'trading' })
  expect(wrapper.get('table').text()).toContain('ag2701')
  expect(wrapper.get('table').text()).toContain('-9')
  expect(wrapper.text()).not.toContain('CNY')
  await wrapper.setProps({ page: 'settlement' })
  expect(wrapper.text()).toContain('consumer-1')
  expect(wrapper.text()).toContain('代次 17')
  await wrapper.setProps({ page: 'accounts' })
  expect(wrapper.get('table').text()).toContain('A31')
})

it('clears stale amounts while the next batch is pending or frozen, or on failed reads', async () => {
  vi.useFakeTimers({ toFake: ['setTimeout', 'clearTimeout'] })
  const fetch = vi
    .fn()
    .mockResolvedValueOnce(Response.json(verified))
    .mockResolvedValueOnce(Response.json({ ...verified, state: 'pending', run: 'run-b' }))
    .mockResolvedValueOnce(Response.json({ ...verified, state: 'frozen', run: 'run-b' }))
    .mockResolvedValueOnce(Response.json({ ...verified, run: 'run-c' }))
    .mockResolvedValueOnce(Response.json({ error: '读取失败' }, { status: 409 }))
    .mockResolvedValueOnce(Response.json({ ...verified, host: 'b' }))
  vi.stubGlobal('fetch', fetch)
  const wrapper = mount(SettledBatch, { props })
  await flushPromises()
  expect(wrapper.text()).toContain('A31')
  for (const state of ['待核验', '已冻结']) {
    await vi.advanceTimersByTimeAsync(3000)
    expect(wrapper.text()).toContain(state)
    expect(wrapper.text()).not.toContain('run-a')
    expect(wrapper.find('table').exists()).toBe(false)
  }
  await vi.advanceTimersByTimeAsync(3000)
  expect(wrapper.text()).toContain('run-c')
  expect(wrapper.text()).toContain('A31')
  for (const message of ['读取失败', '请核对来源与批次']) {
    await vi.advanceTimersByTimeAsync(3000)
    expect(wrapper.get('[role="alert"]').text()).toContain(message)
    expect(wrapper.find('table').exists()).toBe(false)
  }
})

it('ignores a late reply after switching hosts, including a reused account number', async () => {
  let complete!: (reply: Response) => void
  const delayed = new Promise<Response>((resolve) => {
    complete = resolve
  })
  const fetch = vi
    .fn()
    .mockReturnValueOnce(delayed)
    .mockResolvedValueOnce(Response.json({ ...verified, host: 'b', run: 'run-b', state: 'pending' }))
  vi.stubGlobal('fetch', fetch)
  const wrapper = mount(SettledBatch, { props })
  await wrapper.get('select').setValue('b')
  expect(wrapper.emitted('update:host')).toEqual([['b']])
  await wrapper.setProps({ host: 'b' })
  await flushPromises()
  expect(fetch.mock.calls[1][0]).toBe('/api/monitor/settled-batch?host=b')
  complete(Response.json(verified))
  await flushPromises()
  expect(wrapper.text()).toContain('run-b')
  expect(wrapper.text()).not.toContain('run-a')
  expect(wrapper.find('table').exists()).toBe(false)
})

it('never supplies a zero for an incomplete verified account', async () => {
  const settlement = {
    ...verified.settlement,
    accounts: [{ ...verified.settlement.accounts[0], balance: null }],
  }
  vi.stubGlobal('fetch', vi.fn().mockResolvedValueOnce(Response.json({ ...verified, settlement })))
  const wrapper = mount(SettledBatch, { props })
  await flushPromises()
  expect(wrapper.find('table').exists()).toBe(false)
  expect(wrapper.text()).not.toContain('已核验')
  expect(wrapper.text()).toContain('不可用')
})
