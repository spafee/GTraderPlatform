import { afterEach, it, vi, expect } from 'vitest'
import { enableAutoUnmount, mount, flushPromises } from '@vue/test-utils'
import { ElButton, ElDialog } from 'element-plus'
import ArchiveEvents from './ArchiveEvents.vue'
enableAutoUnmount(afterEach)
afterEach(() => vi.unstubAllGlobals())
it('requests only the selected source and clears the prior page on a failed switch', async () => {
  const fetch = vi
    .fn()
    .mockResolvedValueOnce(
      Response.json({
        host: 'a',
        page: { run: 'source-a', updated: '2026-12-30T02:00:00Z', state: 'ended', items: [], next: 12 },
      }),
    )
    .mockResolvedValueOnce(Response.json({ error: '校验失败' }, { status: 409 }))
  vi.stubGlobal('fetch', fetch)
  const wrapper = mount(ArchiveEvents, {
    props: { hosts: ['a', 'b'] },
    global: { components: { ElButton, ElDialog }, stubs: { teleport: true } },
  })
  expect(fetch).not.toHaveBeenCalled()
  await wrapper.get('button').trigger('click')
  await flushPromises()
  expect(wrapper.text()).toContain('source-a')
  await wrapper.get('select').setValue('b')
  await flushPromises()
  expect(fetch.mock.calls[1]?.[0]).toBe('/api/monitor/archive-events?host=b&before=0')
  expect(wrapper.text()).not.toContain('source-a')
  expect(wrapper.get('[role="alert"]').text()).toContain('校验失败')
})
