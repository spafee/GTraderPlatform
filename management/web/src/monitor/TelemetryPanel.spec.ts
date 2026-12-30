import { afterEach, expect, it, vi } from 'vitest'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import TelemetryPanel from './TelemetryPanel.vue'

vi.mock('../live', () => ({ useLiveRefresh: () => {} }))
enableAutoUnmount(afterEach)
afterEach(() => vi.unstubAllGlobals())

it('keeps missing, event-only, stale, active and recovered alarms distinct', async () => {
  let snapshot: object = { configured: true, stale: true }
  vi.stubGlobal(
    'fetch',
    vi.fn(async () => Response.json(snapshot)),
  )
  const panel = mount(TelemetryPanel)
  await flushPromises()
  expect(panel.text()).toContain('尚无有效快照')
  async function refresh(data: object, stale = false) {
    snapshot = { configured: true, stale, data: { state: 'running', warnings: '8', ...data } }
    await panel.get('button').trigger('click')
    await flushPromises()
  }
  await refresh({})
  expect(panel.text()).toContain('缺少分类告警')
  const names = [
    'backlog',
    'stalled',
    'writer_failed',
    'standby',
    'capacity',
    'disk',
    'protected',
    'isolated',
    'copy_lost',
    'telemetry_dropped',
  ]
  const events = Object.fromEntries(names.map((k) => [k, k === 'backlog' ? '1' : '0']))
  await refresh({ alarm_events: events })
  const cells = () =>
    panel
      .get('table[aria-label="分类告警"]')
      .findAll('tbody tr')
      .map((r) => r.findAll('td').map((c) => c.text()))
  expect(cells()).toHaveLength(10)
  expect(cells()[0]).toEqual(['异步积压', '不可用', '不可用', '1', '不可用', '不可用', '不可用'])
  const details = Object.fromEntries(
    names.map((k) => [
      k,
      { active: false, samples: '0', duration_ns: '0', peak: '0', last_recovery_ns: '0' },
    ]),
  )
  details.backlog = {
    active: true,
    samples: '8',
    duration_ns: '3',
    peak: '18446744073709551615',
    last_recovery_ns: '0',
  }
  const full = { alarm_events: events, alarm_details: details }
  await refresh(full)
  expect(cells()[0]).toEqual(['异步积压', '持续中', '8', '1', '3', '18446744073709551615 行', '暂无'])
  expect(cells()[2][1]).toBe('未触发')
  await refresh({ ...full, dropped: '3', alarm_dropped_through: '0' })
  expect(cells()[9][1]).toBe('新丢弃待采样')
  expect(cells()[0][1]).toBe('持续中')
  events.telemetry_dropped = '1'
  details.telemetry_dropped = {
    active: false,
    samples: '1',
    duration_ns: '7',
    peak: '3',
    last_recovery_ns: '7',
  }
  await refresh({ ...full, dropped: '4', alarm_dropped_through: '3' })
  expect(cells()[9][1]).toBe('新丢弃待采样')
  await refresh({ ...full, dropped: '3', alarm_dropped_through: '3' })
  expect(cells()[9][1]).toBe('已恢复')
  await refresh(full, true)
  expect(cells()[0][1]).toBe('历史快照')
  expect(panel.text()).not.toContain('持续中')
  details.backlog = { ...details.backlog, active: false, duration_ns: '14', last_recovery_ns: '14' }
  await refresh(full)
  expect(cells()[0]).toEqual(['异步积压', '已恢复', '8', '1', '14', '18446744073709551615 行', '14'])
})
