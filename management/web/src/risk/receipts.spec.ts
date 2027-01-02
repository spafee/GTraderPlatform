import { mount } from '@vue/test-utils'
import { it, expect } from 'vitest'
import DeskReceipts from './DeskReceipts.vue'
it('区分单条解除和整笔拒绝，保留未核验及旧版回执', async () => {
  const base = {
    account: '8001001',
    at: '2026-12-25T04:00:00Z',
    result: 'restored' as const,
    trader: 'A',
    request: 'req1',
    line: 1,
    releasedBy: '',
  }
  const waiting = {
    ...base,
    account: '8001002',
    at: null,
    result: '' as const,
    request: '',
    trader: '',
    line: 0,
  }
  const page = mount(DeskReceipts, {
    props: {
      rows: [
        { ...base, outcome: 'rejected', reason: '模拟风险限制 #6 拒绝本次委托' },
        waiting,
        { ...waiting, account: '8001003', releasedBy: '987' },
        { ...base, account: '8001004' },
        { ...base, account: '8001005', outcome: 'admitted' },
      ],
    },
  })
  const rows = page.get('tbody')
  for (const label of [
    '已核验解除',
    '委托被拒',
    '模拟风险限制 #6',
    '待核验',
    '解除前无回执',
    '已由 #987 解除',
    '结果未记录',
    '委托已受理',
  ])
    expect(rows.text()).toContain(label)
  await page.get('select').setValue('待核验')
  expect(rows.text()).toContain('8001002')
  expect(rows.text()).not.toContain('8001003')
  await page.get('input').setValue('8001001')
  expect(page.get('[role=status]').text()).toContain('没有匹配')
  await page.get('select').setValue('全部')
  expect(page.get('tbody').text()).toContain('req1')
  expect(page.get('tbody').text()).not.toContain('8001005')
  page.unmount()
})
