import { mount } from '@vue/test-utils'
import { afterEach, expect, it, vi } from 'vitest'
import CounterPasswordPanel from './CounterPasswordPanel.vue'

afterEach(() => vi.unstubAllGlobals())

it('explains all five offline adapters without collecting or submitting credentials', async () => {
  const fetch = vi.fn()
  const xhr = vi.fn()
  vi.stubGlobal('fetch', fetch)
  vi.stubGlobal('XMLHttpRequest', xhr)
  const panel = mount(CounterPasswordPanel)
  expect(panel.text()).toContain('暂不支持修改')
  await panel.get('summary').trigger('click')
  expect(panel.get('details').element.open).toBe(true)
  expect(panel.findAll('dt').map((item) => item.text())).toEqual([
    'CTP',
    '境外易盛 TAP',
    'IBKR',
    'CQG',
    'FIX 4.4',
  ])
  expect(panel.find('input, textarea, form, [contenteditable], button, a').exists()).toBe(false)
  expect(fetch).not.toHaveBeenCalled()
  expect(xhr).not.toHaveBeenCalled()
  panel.unmount()
})
