import {
  amountKeys,
  columns,
  measures,
  sameRange,
  show,
  tables,
  type Statement,
  type Table,
} from './trial'

export interface Change {
  section: string
  record: string
  field: string
  before: string
  after: string
  change: string
}
const identifiers: Record<Table, string[]> = {
  checks: ['name'],
  issues: ['account', 'contract', 'code'],
  positions: ['account', 'market', 'contract', 'side', 'currency'],
  fills: ['account', 'fillId', 'currency'],
  books: ['account', 'currency'],
}

// Align the original decimal strings before subtracting. Missing observations
// have no numerical delta, including transitions between missing and zero.
export function difference(prior: string, current: string) {
  if (![prior, current].every((value) => /^-?\d+(\.\d+)?$/.test(value))) return '不可用'
  const digits = Math.max(...[prior, current].map((v) => v.split('.')[1]?.length ?? 0))
  function integer(v: string) {
    const [whole, fraction = ''] = v.split('.')
    return BigInt(whole + fraction.padEnd(digits, '0'))
  }
  const delta = integer(current) - integer(prior)
  if (delta === 0n) return '0'
  const raw = (delta < 0n ? -delta : delta).toString().padStart(digits + 1, '0')
  const fixed = digits ? raw.slice(0, -digits) + '.' + raw.slice(-digits) : raw
  return (delta < 0n ? '-' : '+') + show('pnl', fixed)
}
type Data = Record<string, string>
function index(rows: Data[], table: Table) {
  const seen = new Map<string, number>()
  const result = new Map<string, Data>()
  for (const row of rows) {
    const keys = identifiers[table].map((k) => row[k])
    // A single contract can report a separate fee issue for each fill.
    // Match the issue text as well so removing one cannot reassign another.
    if (table === 'issues') keys.push(row.message)
    const id = JSON.stringify(keys)
    const suffix = seen.get(id) ?? 0
    seen.set(id, suffix + 1)
    result.set(id + '#' + suffix, row)
  }
  return result
}
export function compare(before: Statement, after: Statement) {
  if (!sameRange(before, after) || before.source !== after.source)
    throw new Error('只能对比相同来源、交易日和范围的试算')
  const result: Change[] = []
  function add(
    section: string,
    record: string,
    key: string,
    field: string,
    a: string | number | undefined,
    b: string | number | undefined,
  ) {
    if (a === b || (a == null && b === '') || (b == null && a === '')) return
    const numeric = amountKeys.has(key) || typeof a === 'number'
    const change = numeric ? difference(String(a), String(b)) : '—'
    if (numeric && change === '0') return
    result.push({ section, record, field, before: show(key, a), after: show(key, b), change })
  }
  add('截止', '样本', 'cutoff', '序号', before.cutoff, after.cutoff)
  add('截止', '样本', 'asOf', '采样时间（北京）', before.asOf, after.asOf)
  for (const key of Object.keys(measures) as (keyof typeof measures)[]) {
    add('合计', '样本 CNY', key, measures[key], before.summary[key], after.summary[key])
  }
  for (const table of Object.keys(tables) as Table[]) {
    const left = index(before[table], table),
      right = index(after[table], table)
    for (const id of new Set([...left.keys(), ...right.keys()])) {
      const a = left.get(id),
        b = right.get(id)
      const record = identifiers[table]
        .map((key) => (a ?? b)![key])
        .filter(Boolean)
        .join(' · ')
      for (const [key, field] of Object.entries(columns[table])) {
        if (identifiers[table].includes(key)) continue
        add(tables[table], record, key, field, a?.[key], b?.[key])
      }
    }
  }
  return result
}
