import { expect, it } from 'vitest'
import { terminalText, notifications, type Alert } from './model'
it('suppresses only optional notifications, retaining source warnings', () => {
  const alerts: Alert[] = [
    { code: 'heap', severity: 'warning', summary: '内存预警' },
    { code: 'freeze', severity: 'critical', summary: '冻结' },
  ]
  expect(notifications(alerts, '仅紧急')).toEqual([alerts[1]])
  expect(notifications(alerts, '全部告警')).toHaveLength(2)
})
it('does not invent connection status from missing terminal rows', () => {
  expect(terminalText({ id: 'A', terminals: 0, online: 0, counters: 3 })).toBe('无终端记录')
  expect(terminalText({ id: 'A', terminals: 2, online: 0, counters: 0 })).toBe('0 / 2')
})
