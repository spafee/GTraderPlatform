import type { Sort, PortfolioView } from '../types'
export const fields: Record<Sort, string> = {
  name: '账户名称',
  id: '账户编号',
  group: '账户分组',
  status: '账户状态',
  equity: '账户权益',
  pnl: '当日盈亏',
  margin: '占用保证金',
  available: '可用资金',
  risk: '风险度',
  fee: '手续费',
}
export function columnLabels(runtime: boolean) {
  return runtime
    ? {
        ...fields,
        group: '交易分区',
        name: '交易明细',
        id: '交易编号',
        equity: '余额',
        pnl: '余额变动',
        risk: '保证金占比',
        status: '交易段',
      }
    : fields
}
export function defaultColumns(view: PortfolioView): Sort[] {
  if (view === 'accounts') return ['name', 'id', 'equity', 'pnl', 'risk', 'status']
  if (view === 'risk') return ['name', 'id', 'group', 'risk', 'margin', 'equity', 'available', 'status']
  return [
    'name',
    'id',
    'group',
    'equity',
    'pnl',
    'margin',
    'available',
    view === 'home' ? 'status' : 'fee',
    'risk',
  ]
}

export type Layout = { columns: Sort[]; sort: Sort; dir: 'asc' | 'desc'; size: number }
export type Filters = { q: string; group: string; status: string; alert: boolean }
export type ViewSettings = Layout & Filters
export type SavedView = { version: number; settings: ViewSettings | null }
export function standard(view: PortfolioView): Layout {
  return {
    columns: defaultColumns(view),
    sort: view === 'risk' ? 'risk' : 'equity',
    dir: 'desc',
    size: view === 'home' ? 8 : 20,
  }
}
export function filtersLabel(f: Filters, view: PortfolioView) {
  return (
    [f.q, f.group, f.status, view === 'risk' ? (f.alert ? '仅预警账户' : '含未预警账户') : '']
      .filter(Boolean)
      .join(' · ') || '无筛选'
  )
}
