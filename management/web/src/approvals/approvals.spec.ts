import { createPinia } from "pinia"
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import { afterEach, expect, it, vi } from 'vitest'
import ElementPlus from 'element-plus'
import { createRouter, createMemoryHistory } from 'vue-router'
import ApprovalsPage from './ApprovalsPage.vue'
enableAutoUnmount(afterEach)
afterEach(() => vi.unstubAllGlobals())

const item = {
  kind: 'mandate',
  id: '9007199254740993',
  target: '0001234',
  applicant: 'first',
  reason: '离线授权',
  at: '2026-12-24T20:00:00Z',
  state: '待复核',
  reviewer: '',
  note: '',
  path: '/mandates',
  query: { account: '0001234', id: '9007199254740993' },
  reviewedAt: null,
}
function result(items = [item]) {
  return Response.json({
    items,
    total: items.length,
    at: '2026-12-25T01:00:00Z',
    todo: 2,
    mine: 3,
    history: 4,
  })
}
async function setup() {
  const router = createRouter({
    history: createMemoryHistory(),
    routes: [
      { path: '/approvals', component: ApprovalsPage },
      { path: '/mandates', component: { template: '<p/>' } },
    ],
  })
  await router.push('/approvals?view=mine&kind=mandate')
  const wrapper = mount(ApprovalsPage, {
    global: { plugins: [createPinia(), router, ElementPlus], stubs: { teleport: true } },
  })
  await flushPromises()
  return { router, wrapper }
}
it('supports incoming mine views and follows the exact scoped object through its own module', async () => {
  const request = vi.fn().mockResolvedValueOnce(result())
  vi.stubGlobal('fetch', request)
  const { router, wrapper } = await setup()
  expect(request.mock.calls[0][0]).toContain('view=mine&kind=mandate')
  expect(wrapper.find('table').attributes('aria-label')).toBe('我的申请')
  await wrapper.get('tbody button').trigger('click')
  await flushPromises()
  expect(wrapper.text()).toContain('2026-12-25 04:00:00')
  expect(wrapper.text()).toContain('离线授权')
  expect(wrapper.text()).not.toContain('确认批准')
  await wrapper
    .findAll('button')
    .find((b) => b.text() === '进入业务页')!
    .trigger('click')
  await flushPromises()
  expect(router.currentRoute.value.path).toBe('/mandates')
  expect(router.currentRoute.value.query).toEqual(item.query)
  expect(request).toHaveBeenCalledOnce()
})
it('does not surface a stale response or navigate to an unexpected business module', async () => {
  let release!: (response: Response) => void
  const request = vi
    .fn()
    .mockReturnValueOnce(
      new Promise<Response>((resolve) => {
        release = resolve
      }),
    )
    .mockResolvedValueOnce(result([{ ...item, reason: '本次待办', path: '/funds' }]))
  vi.stubGlobal('fetch', request)
  const { wrapper } = await setup()
  await wrapper.get('input[aria-label="审批关键词"]').setValue('待办')
  await wrapper.get('nav button').trigger('click')
  await flushPromises()
  expect(new URL(request.mock.calls[1][0], 'https://local.invalid').searchParams.get('q')).toBe('待办')
  release(result())
  await flushPromises()
  expect(wrapper.text()).toContain('本次待办')
  expect(wrapper.text()).not.toContain('离线授权')
  expect(wrapper.text()).not.toContain('前往复核')
  expect(wrapper.get('nav [aria-pressed=true]').text()).toContain('我的待办')
  expect(wrapper.get('nav [aria-pressed=true]').text()).toContain('2')
})
