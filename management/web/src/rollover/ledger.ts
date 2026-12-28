// Money and identifiers arrive as strings. The UI displays the certified
// totals directly, without deriving balances from rounded line items.
export interface Binding {
  account: string
  contract: string
  fillPrice: string
}
export interface Tariff extends Binding {
  version: string
  currency: string
  day: string
  mark?: string
  priceRevision?: string
  opening?: string
  riskMargin: string
  settlementMargin?: string
  openFee: string
  closeTodayFee: string
  closeYesterdayFee: string
  marginSource: string
  feeSource: string
}
export interface Tariffs {
  current: Tariff
  next: Tariff
}
export interface DailyStatement {
  opening: string
  previousLots: string
  opened: string
  closeToday: string
  closeYesterday: string
  closingLots: string
  holdingPnl: string
  closePnl: string
  fee: string
  margin: string
  balance: string
  equity: string
  available: string
  exchangeCost: string
  companyIncome: string
  rebate: string
  discount: string
}
export const statementGroups = [
  {
    title: '持仓变动',
    unit: '手',
    fields: {
      previousLots: '昨仓',
      opened: '今开',
      closeToday: '平今',
      closeYesterday: '平昨',
      closingLots: '结存',
    },
  },
  {
    title: '每日结算',
    fields: {
      opening: '期初余额',
      holdingPnl: '持仓盯市盈亏',
      closePnl: '平仓盈亏',
      fee: '手续费',
      balance: '结算余额',
    },
  },
  {
    title: '手续费明细',
    fields: {
      exchangeCost: '交易所成本',
      discount: '公司减免',
      rebate: '公司返还',
      companyIncome: '公司净收入',
    },
  },
  { title: '结算后资金', fields: { equity: '权益', margin: '占用保证金', available: '日结可用资金' } },
] as const satisfies ReadonlyArray<{
  title: string
  unit?: string
  fields: Partial<Record<keyof DailyStatement, string>>
}>

export function bindingIssue(b: Binding) {
  if (!/^\d{6,18}$/.test(b.account)) return '请填写 6 至 18 位账户编号'
  if (!/^[A-Z][A-Z0-9._-]{0,23}$/.test(b.contract)) return '请填写市场对应的合约代码'
  if (!/^(0|[1-9]\d{0,9})(\.\d{1,8})?$/.test(b.fillPrice) || /^0(\.0+)?$/.test(b.fillPrice))
    return '请填写大于 0 的首次模拟成交价，最多 8 位小数'
  return ''
}

export function matchesTariffs(
  binding: Binding | undefined,
  day: string,
  rates: Tariffs | undefined,
  next?: string,
): rates is Tariffs {
  if (!binding || bindingIssue(binding) || !rates?.current || !rates?.next) return false
  const { current, next: following } = rates
  return (
    !!current.currency &&
    !!current.priceRevision &&
    amount(current.opening) &&
    amount(current.mark) &&
    amount(current.settlementMargin) &&
    current.mark === following.fillPrice &&
    current.day === day &&
    following.day > day &&
    (!next || following.day === next) &&
    [current, following].every(
      (t) =>
        typeof t.version === 'string' &&
        /^[1-9]\d*$/.test(t.version) &&
        amount(t.fillPrice) &&
        amount(t.riskMargin) &&
        amount(t.openFee) &&
        !!t.feeSource &&
        !!t.marginSource &&
        t.account === binding.account &&
        t.contract === binding.contract &&
        t.currency === current.currency,
    )
  )
}

function amount(raw?: string): raw is string {
  return typeof raw === 'string' && /^\d+(?:\.\d+)?$/.test(raw)
}

function signedAmount(raw?: string): raw is string {
  return typeof raw === 'string' && /^-?\d+(?:\.\d+)?$/.test(raw)
}

export function completeStatement(statement?: DailyStatement) {
  return (
    !!statement &&
    statementGroups.every((group) =>
      Object.keys(group.fields).every((key) => signedAmount(statement[key as keyof DailyStatement])),
    )
  )
}

export function decimalLabel(raw?: string) {
  if (!signedAmount(raw)) return '不可用'
  const [integer, decimal] = raw.split('.')
  return integer.replace(/\B(?=(\d{3})+(?!\d))/g, ',') + (decimal ? '.' + decimal : '')
}
