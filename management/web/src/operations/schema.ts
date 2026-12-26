export type Kind = 'exchange' | 'product' | 'contract' | 'fx' | 'calendar' | 'parameter'
export type Fields = Record<string, string>
export interface RecordRow {
  fields: Fields
  version: number
}
export interface Page {
  items: RecordRow[]
  total: number
  pageSize: number
}
export interface Field {
  id: string
  label: string
  immutable?: boolean
  input?: 'code' | 'date' | 'decimal' | 'integer'
  hint?: string
  choices?: Record<string, string>
  lookup?: 'exchange' | 'product'
}

interface Catalog {
  title: string
  hint: string
  fields: Field[]
}
const market: Field = { id: 'market', label: '交易所', immutable: true, lookup: 'exchange' }
const day: Field = { id: 'day', label: '日期', immutable: true, input: 'date' }
const code: Field = { id: 'code', label: '代码', immutable: true, input: 'code' }
const name: Field = { id: 'name', label: '名称' }
const states = { open: '交易日', closed: '休市' }
const settings = { riskAlert: '风险度预警线', maxLots: '单笔手数上限' }

export const catalogs: Record<Kind, Catalog> = {
  exchange: {
    title: '交易所',
    hint: '使用市场当地时区标记交易日期。',
    fields: [code, name, { id: 'timezone', label: '时区', hint: '例如 Asia/Shanghai' }],
  },
  product: {
    title: '品种',
    hint: '品种代码在当前管理库中唯一。所属市场与计价币种创建后不可修改。',
    fields: [
      code,
      name,
      market,
      {
        id: 'currency',
        label: '计价币种',
        input: 'code',
        immutable: true,
        hint: '三个大写字母，如 CNY',
      },
    ],
  },
  contract: {
    title: '合约',
    hint: '按合约维护到期日、乘数及最小变动价位。价格单位沿用品种计价币种。',
    fields: [
      code,
      { id: 'product', label: '品种', lookup: 'product', immutable: true },
      { id: 'expires', label: '到期日', input: 'date' },
      { id: 'multiplier', label: '合约乘数', input: 'integer' },
      { id: 'tick', label: '最小变动价位', input: 'decimal' },
    ],
  },
  fx: {
    title: '汇率',
    hint: '每 1 单位基准币兑换的报价币数量。缺失日期不沿用历史汇率。',
    fields: [
      { ...day, label: '报价日' },
      { id: 'base', label: '基准币', input: 'code', immutable: true },
      { id: 'quote', label: '报价币', input: 'code', immutable: true },
      { id: 'rate', label: '汇率', input: 'decimal' },
    ],
  },
  calendar: {
    title: '交易日历',
    hint: '交易日由各交易所分别维护。修改日历不会切换系统交易日。',
    fields: [
      market,
      { ...day, label: '市场日期' },
      { id: 'state', label: '交易安排', choices: states },
      { id: 'note', label: '备注' },
    ],
  },
  parameter: {
    title: '参数草稿',
    hint: '结算中心按市场和拟生效日预览草稿。参数尚未发布，实际生效值不可用。',
    fields: [
      market,
      { id: 'setting', label: '参数名称', choices: settings, immutable: true },
      { ...day, label: '拟生效日' },
      { id: 'value', label: '候选值', input: 'decimal' },
    ],
  },
}

export const references: Kind[] = ['exchange', 'product', 'contract', 'fx']

export function showField(field: Field, values: Fields) {
  const raw = values[field.id]
  if (!raw) return '—'
  if (field.id === 'value') return raw + (values.setting === 'riskAlert' ? '%' : ' 手')
  return field.choices?.[raw] ?? raw
}

export function identity(kind: Kind, row: RecordRow) {
  return JSON.stringify(catalogs[kind].fields.filter((f) => f.immutable).map((f) => row.fields[f.id]))
}

export function isAmount(field: Field) {
  return field.input === 'decimal' || field.input === 'integer'
}
