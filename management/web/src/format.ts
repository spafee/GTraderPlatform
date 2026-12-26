import Decimal from 'decimal.js'
function decimal(value: string | null | undefined) {
  if (value == null || !/^-?\d+(\.\d+)?$/.test(value)) return
  return new Decimal(value)
}
export function money(value: string | null | undefined, signed = false) {
  const n = decimal(value)
  if (!n) return '—'
  const [whole, fraction] = n.toFixed(2).split('.')
  return (signed && n.gt(0) ? '+' : '') + whole.replace(/\B(?=(\d{3})+(?!\d))/g, ',') + '.' + fraction
}
export function percent(value: string | null | undefined) {
  const n = decimal(value)
  return n ? n.toFixed() + '%' : '—'
}
export function riskPercent(value: string | null) {
  const n = decimal(value)
  return n ? n.toFixed(2) + '%' : '—'
}
export function riskHigh(value: string | null) {
  return decimal(value)?.gte(65) ?? false
}
export function timestamp(value: string) {
  const date = new Date(value)
  if (Number.isNaN(date.getTime())) return '—'
  return new Intl.DateTimeFormat('sv-SE', {
    timeZone: 'Asia/Shanghai',
    year: 'numeric',
    month: '2-digit',
    day: '2-digit',
    hour: '2-digit',
    minute: '2-digit',
    second: '2-digit',
  }).format(date)
}
