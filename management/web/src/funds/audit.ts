import { kinds, type Kind } from './model'

type Snapshot = Record<string, unknown>

export function fundAuditId(entry?: {
  result: string
  route: string
  target: string
  after: Snapshot | null
}) {
  if (
    entry?.result !== 'success' ||
    !/^POST \/api\/funds\/requests(\/:id\/review)?$/.test(entry.route) ||
    !/^[1-9]\d{0,18}$/.test(entry.target) ||
    entry.after?.id !== entry.target
  )
    return ''
  return entry.target
}

export const fundTitles: Record<string, string> = {
  id: '资金申请编号',
  clientId: '客户端申请编号',
  kind: '业务类型',
  account: '账户编号',
  amount: '申请金额',
  peer: '对手账户',
  peerCurrency: '对手币种',
  peerAmount: '对手金额',
  originalId: '原申请编号',
  state: '审批状态',
  reason: '申请原因',
  applicant: '经办人',
  submittedAt: '申请时间',
  reviewer: '复核人',
  reviewNote: '复核意见',
  reviewedAt: '复核时间',
  fxRate: '换汇汇率',
  fxVersion: '汇率版本',
  twoStage: '分级审批',
  firstReviewer: '初审人',
  firstNote: '初审意见',
  firstAt: '初审时间',
  canReverse: '当时可冲正',
}

// Use each recorded snapshot independently. The first decision changes the
// approval stage even though the persisted request state remains pending.
export function fundAuditValue(snapshot: Snapshot, key: string) {
  const value = snapshot[key]
  if (key === 'kind' && typeof value === 'string' && Object.hasOwn(kinds, value))
    return kinds[value as Kind]
  if (key !== 'state') return value
  if (value === 'approved') return '已过账'
  if (value === 'rejected') return '已驳回'
  if (value !== 'pending') return value
  if (snapshot.twoStage !== true) return '待复核'
  return snapshot.firstReviewer ? '待终审' : '待初审'
}
