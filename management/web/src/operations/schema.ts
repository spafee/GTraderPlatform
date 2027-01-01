export type Lookup = 'region' | 'category' | 'currency' | 'exchange' | 'product' | 'contract'
export type Kind =
  | Lookup
  | 'lifecycle'
  | 'option'
  | 'fx'
  | 'rule'
  | 'price'
  | 'mapping'
  | 'calendar'
  | 'session'
  | 'productsession'
  | 'productspec'
  | 'parameter'
export type Fields = Record<string, string>
export interface RecordRow {
  state?: 'pending' | 'rejected' | 'approved' | 'legacy'
  published?: string | null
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
  input?: 'code' | 'date' | 'time' | 'datetime-local' | 'decimal' | 'integer'
  hint?: string
  choices?: Record<string, string>
  lookup?: Lookup
  optional?: boolean
  defaultValue?: string
}

interface Catalog {
  title: string
  hint: string
  keys: string[]
  fields: Field[]
}

// Keep wire order for CSV/XLSX. Primary keys and some parent references cannot be edited.
function catalog(title: string, hint: string, keys: string[], fields: Field[]): Catalog {
  return {
    title,
    hint,
    keys,
    fields: fields.map((f) => (keys.includes(f.id) ? { ...f, immutable: true } : f)),
  }
}

const market: Field = { id: 'market', label: '交易所', lookup: 'exchange' }
const day: Field = { id: 'day', label: '交易日', input: 'date' }
const code: Field = { id: 'code', label: '代码', input: 'code' }
const name: Field = { id: 'name', label: '名称' }
const note: Field = { id: 'note', label: '备注', optional: true }
const contract: Field = { id: 'contract', label: '合约', lookup: 'contract' }
const stages = {
  listed: '上市',
  suspended: '停牌',
  resumed: '复牌',
  expired: '到期',
  delivered: '交割',
  delisted: '摘牌',
}
const entities = { exchange: '交易所', product: '品种', contract: '合约' }
const states = { open: '交易日', closed: '休市' }
const settings = { riskAlert: '风险度预警线', maxLots: '单笔手数上限' }
export const bases = { realtime: '实时快照', settlement: '结算汇率', legacy: '历史未分类' }

export const catalogs: Record<Kind, Catalog> = {
  region: catalog(
    '国家及地区',
    '国家、地区与监管市场共同描述交易所所属区域。',
    ['code'],
    [
      code,
      { id: 'country', label: '国家' },
      { id: 'area', label: '地区' },
      { id: 'regulator', label: '监管市场' },
    ],
  ),
  category: catalog(
    '品种类别',
    '按品种类别归类管理。已使用的类别代码不可变更。',
    ['code'],
    [code, name],
  ),
  currency: catalog(
    '币种',
    '精度表示结算时保留的小数位数。未知规则需要单独补充。',
    ['code'],
    [
      { ...code, hint: '三个大写字母，如 CNY' },
      name,
      { id: 'digits', label: '结算精度', input: 'integer', hint: '保留 0–8 位小数' },
      {
        id: 'rounding',
        label: '舍入规则',
        choices: { half_up: '四舍五入', half_even: '银行家舍入', truncate: '截断' },
      },
    ],
  ),
  exchange: catalog(
    '交易所',
    '交易日期与时段按市场当地时区解释。地区未明确时可标记为待补充。',
    ['code'],
    [
      code,
      name,
      { id: 'timezone', label: '时区', hint: 'IANA 时区，例如 Asia/Shanghai' },
      { id: 'region', label: '国家及地区', lookup: 'region', defaultValue: 'UNKNOWN' },
    ],
  ),
  product: catalog(
    '品种',
    '品种代码在当前管理库中唯一。所属市场与计价币种创建后不可修改。',
    ['code'],
    [
      code,
      { ...market, immutable: true },
      name,
      { id: 'currency', label: '计价币种', lookup: 'currency', immutable: true },
      { id: 'category', label: '品种类别', lookup: 'category', defaultValue: 'UNKNOWN' },
    ],
  ),
  productspec: catalog(
    '品种规格',
    '合约录入和开盘前检查可参考以下规格。调整品种规格不会修改已有合约。交易单位请写明每手对应的计量单位。',
    ['product'],
    [
      { id: 'product', label: '品种', lookup: 'product' },
      { id: 'multiplier', label: '乘数', input: 'integer' },
      { id: 'tick', label: '最小变动价位', input: 'decimal' },
      { id: 'tradeunit', label: '交易单位', hint: '例如 千克/手，最多 40 个字' },
    ],
  ),
  contract: catalog(
    '合约',
    '所属品种创建后不可修改。最后交易日当天仍可按授权和时段交易，之后不接受新委托。留空时沿用到期日和上市状态检查。',
    ['code'],
    [
      code,
      { id: 'product', label: '品种', lookup: 'product', immutable: true },
      { id: 'expires', label: '到期日', input: 'date' },
      { id: 'multiplier', label: '合约乘数', input: 'integer' },
      { id: 'tick', label: '最小变动价位', input: 'decimal' },
      { id: 'lasttrade', label: '最后交易日', input: 'date', optional: true },
    ],
  ),
  lifecycle: catalog(
    '合约生命周期',
    '按合约和日期维护上市、停复牌、到期、交割及摘牌事件。',
    ['contract', 'day'],
    [
      contract,
      { ...day, label: '事件日期' },
      { id: 'stage', label: '生命周期事件', choices: stages },
      note,
    ],
  ),
  option: catalog(
    '期权参数',
    '期权合约和标的合约需分别建档，且不可相同。',
    ['contract'],
    [
      { ...contract, label: '期权合约' },
      { id: 'underlying', label: '标的合约', lookup: 'contract' },
      { id: 'strike', label: '行权价', input: 'decimal' },
      { id: 'side', label: '认购认沽', choices: { call: '认购', put: '认沽' } },
      { id: 'exercise', label: '行权方式', choices: { european: '欧式', american: '美式' } },
    ],
  ),
  fx: catalog(
    '汇率',
    '每 1 单位基准币兑换的报价币数量。实时快照为离线日记录。不同日期和口径的汇率不可相互替代。',
    ['base', 'quote', 'day', 'basis'],
    [
      { id: 'base', label: '基准币', lookup: 'currency' },
      { id: 'quote', label: '报价币', lookup: 'currency' },
      { ...day, label: '报价日' },
      { id: 'basis', label: '汇率口径', choices: bases },
      { id: 'rate', label: '汇率', input: 'decimal' },
    ],
  ),
  rule: catalog(
    '交易规则',
    '按合约及交易日维护单笔报单量范围和涨跌停价格。',
    ['contract', 'day'],
    [
      contract,
      day,
      { id: 'minlots', label: '最小报单量（手）', input: 'integer' },
      { id: 'maxlots', label: '最大报单量（手）', input: 'integer' },
      { id: 'lowerlimit', label: '跌停价', input: 'decimal' },
      { id: 'upperlimit', label: '涨停价', input: 'decimal' },
    ],
  ),
  price: catalog(
    '价格数据',
    '单条、批量或恢复的价格均需另一人复核。结算只取生效价，首次通过前按缺价处理。下载的文件使用录入值。',
    ['contract', 'day'],
    [
      contract,
      day,
      { id: 'prevclose', label: '昨收价', input: 'decimal' },
      { id: 'prevsettle', label: '昨结算价', input: 'decimal' },
      { id: 'settlement', label: '当日结算价', input: 'decimal' },
    ],
  ),
  mapping: catalog(
    '柜台映射',
    '同一柜台、同一对象类型的外部代码不可重复。外部代码保留原始大小写。',
    ['counter', 'entity', 'internal'],
    [
      { id: 'counter', label: '柜台代码', input: 'code' },
      { id: 'entity', label: '映射类型', choices: entities },
      { id: 'internal', label: '内部代码' },
      { id: 'external', label: '外部代码', hint: '最多 48 位，可含点、下划线或短横线' },
    ],
  ),
  calendar: catalog(
    '交易日历',
    '各市场独立维护。特殊交易日可安排交易或休市。修改日历不会切换系统交易日。',
    ['market', 'day'],
    [
      market,
      { ...day, label: '市场日期' },
      { id: 'state', label: '交易安排', choices: states },
      note,
      {
        id: 'daytype',
        label: '日期类型',
        choices: { workday: '工作日', holiday: '节假日', special: '特殊交易日' },
      },
    ],
  ),
  session: catalog(
    '交易时段',
    '先维护交易日历。时段使用交易所当地自然日期，含开始时刻、不含结束时刻。跨夜时段需显式指定起止日期。',
    ['market', 'day', 'slot'],
    [
      market,
      { ...day, label: '所属交易日' },
      { id: 'slot', label: '时段代码', input: 'code', hint: '如 AM1 或 NIGHT' },
      {
        id: 'phase',
        label: '时段类型',
        choices: { day: '日盘', night: '夜盘', auction: '集合竞价', break: '休市' },
      },
      { id: 'startday', label: '当地开始日期', input: 'date' },
      { id: 'starttime', label: '开始时间', input: 'time' },
      { id: 'endday', label: '当地结束日期', input: 'date' },
      { id: 'endtime', label: '结束时间', input: 'time' },
    ],
  ),
  productsession: catalog(
    '品种时段',
    '未单独设置时跟随市场。可将已有市场时段设为品种休市，或在该时段内缩短交易时间。起止使用交易所当地日期和时间，含开始、不含结束。',
    ['market', 'product', 'day', 'slot'],
    [
      market,
      { id: 'product', label: '品种', lookup: 'product' },
      { ...day, label: '所属交易日' },
      { id: 'slot', label: '市场时段代码', input: 'code', hint: '如 AM 或 NIGHT' },
      {
        id: 'arrangement',
        label: '品种安排',
        choices: { inherit: '跟随市场', closed: '休市', window: '指定时段' },
      },
      { id: 'openat', label: '当地开始时刻', input: 'datetime-local', optional: true },
      { id: 'closeat', label: '当地结束时刻', input: 'datetime-local', optional: true },
    ],
  ),
  parameter: catalog(
    '参数草稿',
    '保存草稿不会生效。单笔手数上限可申请发布到模拟交易，风险度预警线仅供预览。',
    ['market', 'setting', 'day'],
    [
      market,
      { id: 'setting', label: '参数名称', choices: settings },
      { ...day, label: '拟生效日' },
      { id: 'value', label: '候选值', input: 'decimal' },
    ],
  ),
}

export const references: Kind[] = [
  'exchange',
  'product',
  'productspec',
  'contract',
  'fx',
  'currency',
  'region',
  'category',
  'lifecycle',
  'option',
  'rule',
  'price',
  'mapping',
]
export const calendarKinds: Kind[] = ['calendar', 'session', 'productsession']

export function showField(field: Field, values: Fields) {
  const raw = values[field.id]
  if (!raw && field.id === 'lasttrade') return '未单独设置'
  if (!raw) return field.id === 'basis' ? bases.legacy : '—'
  if (field.id === 'value') return raw + (values.setting === 'riskAlert' ? '%' : ' 手')
  if ((field.id === 'region' || field.id === 'category') && raw === 'UNKNOWN') return '待补充'
  return field.choices?.[raw] ?? raw
}

export function identity(kind: Kind, row: RecordRow) {
  return JSON.stringify(catalogs[kind].keys.map((id) => row.fields[id]))
}

export function isAmount(field: Field) {
  return field.input === 'decimal' || field.input === 'integer'
}

export function lookupFor(field: Field, values: Fields): Lookup | undefined {
  if (field.id === 'internal' && Object.hasOwn(entities, values.entity)) return values.entity as Lookup
  return field.lookup
}

export function lookupLabel(row: RecordRow) {
  const f = row.fields
  const description = f.name || [f.country, f.area, f.regulator].filter(Boolean).join(' · ') || f.product
  return [f.code, description].filter(Boolean).join(' · ')
}
