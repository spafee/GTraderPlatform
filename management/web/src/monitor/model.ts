export const statuses = {
  ok: '正常',
  warning: '预警',
  critical: '紧急',
  info: '观测',
  missing: '缺少依据',
}
export interface Metric {
  name: string
  status: keyof typeof statuses
  value: string
  source: string
}
export interface Alert {
  code: string
  severity: 'warning' | 'critical'
  summary: string
}
export interface Incident extends Alert {
  id: string
  openedAt: string
  closedAt: string | null
  version: number
}
export interface AccountConnection {
  id: string
  terminals: number
  online: number
  counters: number
}
export interface Monitor {
  snapshot: {
    at: string
    heartbeat: string | null
    heap: number
    version: number
    config: { retainDays: string; alerts: string }
    rows: Metric[]
    alerts: Alert[]
  }
  items: Incident[]
  total: number
}
export function notifications(alerts: Alert[], mode: string) {
  return mode === '仅紧急' ? alerts.filter((i) => i.severity === 'critical') : alerts
}
export function terminalText(item: AccountConnection) {
  return item.terminals ? item.online + ' / ' + item.terminals : '无终端记录'
}
