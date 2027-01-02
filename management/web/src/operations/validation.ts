import Decimal from 'decimal.js'
import { catalogs, type Field, type Fields, type Kind } from './schema'

const codePattern = /^[A-Z][A-Z0-9._-]{0,23}$/
const currencyPattern = /^[A-Z]{3}$/
const datePattern = /^\d{4}-\d\d-\d\d$/
const timePattern = /^(?:[01]\d|2[0-3]):[0-5]\d$/
const decimalPattern = /^(0|[1-9]\d{0,9})(\.\d{1,8})?$/

export function isDate(value: string) {
  if (!datePattern.test(value) || value.startsWith('0000')) return false
  const utc = new Date(value + 'T00:00:00Z')
  return Number.isFinite(utc.valueOf()) && utc.toISOString().startsWith(value + 'T')
}

function fieldError(kind: Kind, field: Field, values: Fields) {
  const { id, label, input, choices } = field
  const value = values[id]
  if (!value) return field.optional ? '' : '请填写' + label
  if (choices && !Object.hasOwn(choices, value)) return '请选择有效的' + label
  if (input === 'date' && !isDate(value)) return '请填写有效的' + label
  if (
    input === 'datetime-local' &&
    (value.length !== 16 ||
      value[10] !== 'T' ||
      !isDate(value.slice(0, 10)) ||
      !timePattern.test(value.slice(11)))
  )
    return label + '请填写有效日期和时间，精确到分钟'
  if (input === 'time' && !timePattern.test(value)) return label + '请使用 24 小时制，精确到分钟'
  if (id === 'tradeunit' && Array.from(value).length > 40) return '交易单位最多 40 个字'
  if (id === 'digits') return /^[0-8]$/.test(value) ? '' : '结算精度应为 0–8 位'
  if ((kind === 'currency' && id === 'code') || ['currency', 'base', 'quote'].includes(id))
    return currencyPattern.test(value) ? '' : label + '应为三个大写字母'
  if (input === 'code' && !codePattern.test(value))
    return label + '须以大写字母开头，最多 24 位，可含数字、点、下划线或短横线'
  if (id === 'external' && !/^[A-Za-z0-9][A-Za-z0-9._-]{0,47}$/.test(value))
    return '外部代码以字母或数字开头，最多 48 位，可含点、下划线或短横线'
  if (input === 'integer' || (id === 'value' && values.setting === 'maxLots'))
    return /^[1-9]\d{0,8}$/.test(value) ? '' : label + '应为不超过 9 位的正整数'
  if (input === 'decimal') {
    if (!decimalPattern.test(value) || new Decimal(value).lte(0))
      return label + '须大于零，整数最多 10 位，小数最多 8 位'
    if (id === 'value' && new Decimal(value).gt(100)) return '风险度预警线不可超过 100%'
  }
  return ''
}

// The server checks foreign keys, market-local DST and overlapping sessions at commit.
export function validateRecord(kind: Kind, fields: Fields) {
  for (const field of catalogs[kind].fields) {
    const error = fieldError(kind, field, fields)
    if (error) return error
  }
  switch (kind) {
    case 'fx':
      if (fields.base === fields.quote) return '基准币与报价币不能相同'
      break
    case 'option':
      if (fields.contract === fields.underlying) return '期权合约与标的合约不能相同'
      break
    case 'rule':
      if (new Decimal(fields.minlots).gt(fields.maxlots)) return '最小报单量不得超过最大报单量'
      if (new Decimal(fields.lowerlimit).gte(fields.upperlimit)) return '跌停价须低于涨停价'
      break
    case 'calendar':
      if (
        (fields.state === 'open' && fields.daytype === 'holiday') ||
        (fields.state === 'closed' && fields.daytype === 'workday')
      )
        return '工作日须安排交易，节假日须安排休市，例外请选特殊交易日'
      break
    case 'contract':
      if (fields.lasttrade && fields.lasttrade > fields.expires) return '最后交易日不能晚于到期日'
      break
    case 'productsession':
      if (fields.arrangement === 'window') {
        if (!fields.openat || !fields.closeat) return '指定时段须填写当地开始和结束时刻'
        if (fields.openat >= fields.closeat) return '结束时刻须晚于开始时刻'
      } else if (fields.openat || fields.closeat) return '跟随市场或休市时请留空起止时刻'
      break
    case 'session':
      if (fields.startday + fields.starttime >= fields.endday + fields.endtime)
        return '结束时刻须晚于开始时刻，跨夜请核对当地结束日期'
      break
  }
  return ''
}
