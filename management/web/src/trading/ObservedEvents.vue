<script setup lang="ts">
import { computed, reactive, ref } from 'vue'
import { useRead } from '../useRead'
import { useSession } from '../session'
import { timestamp } from '../format'

const proof = ref(false)
const session = useSession()
const comparison: Record<string, string> = {
  unknown: '未决',
  independent: '独立凭证',
  matched: '一致',
  missing: '缺少观测',
  duplicate: '观测重复',
  mismatch: '字段不符',
  extra: '多余观测',
}
const receipts: Record<string, string> = { confirmed: '已确认', conflict: '冲突', unknown: '待核对' }
type Row = {
  signed_basis?: string
  spread?: string
  closed?: string
  oms_lots?: string
  effective_lots?: string
  filled?: string
  available_delta?: string
  fee_delta?: string
  margin_delta?: string
  comparison?: string
  receipt?: string
  cut?: string
  external?: string
  internal?: string
  reserved?: string
  original?: string
  original_ticks?: string
  ticks?: string
  available?: string
  fee?: string
  used_margin?: string
  frozen_margin?: string
  frozen_fees?: string
  notional?: string
  correction?: string

  sequence: string
  day: string
  kind: string
  generation: string
  account?: string
  resolved_account?: string
  book?: string
  venue?: string
  instrument?: string
  order?: string
  execution?: string
  lots?: string
  price_ticks?: string
  limit_ticks?: string
  net_lots?: string
  side?: string
  revision?: string
  change?: string
  order_lots?: string
  exposure?: Record<string, string>
  reason?: string
  cancel_request?: string
  venue_session?: string
  prior?: string
  source_sequence?: string
  observed_sequence?: string
}
type Snapshot =
  | { configured: false }
  | {
      configured: true
      run: string
      cut: string
      state: string
      at: string
      stale: boolean
      issues?: Record<string, number>
      total?: number
      differences?: number
      segments?: number
      confirmed?: number
      frozen?: boolean
      summary?: {
        basis: 'segment_projection'
        orders: string
        fills: string
        unknown: string
        conflicts: string
        frozen_lots: string
        unsettled_lots: string
      } | null
      items: Row[]
      more: boolean
    }
const labels: Record<string, string> = {
  binding: '合约绑定',
  submit: '柜台收到委托',
  accepted: '受理回报',
  fill: '成交',
  cancel_request: '申请撤单',
  cancelled: '撤单确认',
  rejected: '拒单',
  correction: '成交更正',
  position: '持仓快照',
  funds: '资金快照',
  refusal: '本地拒绝',
}
const evidenceLabels: Record<string, string> = {
  fifo: '段内逐笔核仓',
  capital: '资金四方核对',
  order: '委托核对',
  cost: '逐笔费用',
  effective: '有效成交',
  correction: '多余更正',
}
const kinds = computed(() =>
  proof.value
    ? {
        ...Object.fromEntries(
          Object.entries(labels).filter(([k]) => !['binding', 'refusal', 'correction'].includes(k)),
        ),
        ...evidenceLabels,
      }
    : labels,
)
const draft = reactive({ account: '', day: '', kind: '', differences: '0' })
function toggle(value: boolean) {
  if (proof.value === value) return
  proof.value = value
  draft.kind = ''
  draft.differences = '0'
  search()
}
const applied = ref({ ...draft })
const cursors = ref<string[]>([])
const cut = ref('')
const path = computed(
  () =>
    (proof.value ? '/api/monitor/evidence?' : '/api/monitor/events?') +
    new URLSearchParams({
      ...applied.value,
      ...(cursors.value.length ? { before: cursors.value.at(-1)!, cut: cut.value } : {}),
    }),
)
const { data, error, refresh } = useRead<Snapshot>(path)
const download = computed(() =>
  data.value?.configured && proof.value
    ? '/api/monitor/evidence?' +
      new URLSearchParams({ ...applied.value, cut: data.value.cut, export: '1' })
    : '',
)
function search() {
  applied.value = { ...draft }
  cursors.value = []
  cut.value = ''
  refresh()
}
function next() {
  if (!data.value?.configured || !data.value.more) return
  cut.value = data.value.cut
  cursors.value.push(data.value.items.at(-1)!.sequence)
}
function describe(r: Row) {
  if (r.kind === 'correction') {
    const change =
      r.change === 'reverse'
        ? '冲销'
        : r.change === 'replace'
          ? `替换为 ${r.lots || '—'} 手 × ${r.price_ticks || '—'} 跳`
          : '更正类型未知'
    return `${change} · 修订 ${r.prior || '—'} → ${r.revision || '—'} · 更正号 ${r.correction || '—'}`
  }
  if (proof.value) {
    if (r.kind === 'fifo')
      return (
        '逐笔净仓 / 账面 ' +
        r.net_lots +
        ' / ' +
        r.lots +
        ' 手 · 平仓 ' +
        r.closed +
        ' 手 · 平仓价差 ' +
        r.spread +
        ' · 有符号持仓成本 ' +
        r.signed_basis +
        '（跳×手，段内 FIFO）'
      )
    if (r.kind === 'capital')
      return (
        '委托 / 有效成交 / 风险 ' +
        [r.oms_lots, r.effective_lots, r.filled].map((x) => x ?? '不可用').join(' / ') +
        ' 手 · 可用差 ' +
        (r.available_delta ?? '不可用') +
        ' · 费差 ' +
        (r.fee_delta ?? '不可用') +
        ' · 保证金差 ' +
        (r.margin_delta ?? '不可用') +
        '（美分）'
      )
    if (r.kind === 'funds' || r.kind === 'cost')
      return (
        (r.kind === 'funds' ? '可用 ' + r.available : '成交额 ' + r.notional) +
        ' · 保证金 ' +
        r.used_margin +
        ' · 手续费 ' +
        r.fee +
        ' · 冻结保证金 ' +
        r.frozen_margin +
        ' · 冻结手续费 ' +
        r.frozen_fees +
        '（美分）'
      )
    if (r.kind === 'order')
      return '内部 ' + r.internal + ' · 外部 ' + r.external + ' · 预留 ' + r.reserved + ' 手'
    if (r.kind === 'position') return '段内净持仓 ' + r.lots + ' 手'
    if (r.kind === 'effective')
      return (
        (r.side === 'buy' ? '买 · ' : r.side === 'sell' ? '卖 · ' : '') +
        '原 ' +
        r.original +
        ' 手 × ' +
        r.original_ticks +
        ' 跳 → ' +
        (r.ticks ? r.lots + ' 手 × ' + r.ticks + ' 跳' : '已冲销') +
        (r.correction ? ' · 更正号 ' + r.correction : '')
      )
    if (r.kind === 'fill') return r.lots + ' 手 × ' + r.ticks + ' 跳'
    return '委托 ' + r.order_lots + ' 手 · 限价 ' + r.limit_ticks + ' 跳'
  }
  if (r.kind === 'funds') {
    const e = r.exposure
    return e
      ? '可用 ' +
          e.available +
          ' · 保证金 ' +
          e.used_margin +
          ' · 手续费 ' +
          e.commission +
          ' · 冻结保证金 ' +
          e.frozen_margin +
          ' · 冻结手续费 ' +
          e.frozen_fees +
          '（美分）'
      : '资金不可用'
  }
  if (r.kind === 'position') return r.net_lots == null ? '持仓不可用' : '净持仓 ' + r.net_lots + ' 手'
  if (r.kind === 'refusal') return r.reason
  if (r.kind === 'binding') return '策略簿 ' + r.book
  if (r.kind === 'fill') return r.lots + ' 手 × ' + r.price_ticks + ' 跳'
  return (
    (r.side === 'buy' ? '买' : '卖') +
    ' ' +
    r.order_lots +
    ' 手 · 限价 ' +
    r.limit_ticks +
    ' 跳' +
    (r.cancel_request ? ' · 撤单号 ' + r.cancel_request : '')
  )
}
</script>
<template>
  <section aria-label="持续交易观测">
    <div class="toolbar">
      <el-button :type="!proof ? 'primary' : 'default'" @click="toggle(false)">观测记录</el-button>
      <el-button :type="proof ? 'primary' : 'default'" @click="toggle(true)">独立核账</el-button>
    </div>
    <p v-if="proof" class="muted">
      离线柜台原始记录与结算凭证按归档截止核对。包含各段资金快照，请勿跨段累加。
    </p>
    <p v-else class="muted">
      离线监控 · 仅展示已采集的事件。序号可能因采样覆盖或文件轮转不连续，不能据此确认结算入账。
    </p>
    <form class="toolbar" @submit.prevent="search">
      <input type="date" :aria-label="proof ? '核账交易日' : '观测交易日'" v-model="draft.day" />
      <input
        v-model.trim="draft.account"
        aria-label="模拟账户号"
        placeholder="模拟账户号"
        inputmode="numeric"
        pattern="[1-9][0-9]{0,19}"
      />
      <select v-model="draft.kind" aria-label="事件类型">
        <option value="">全部事件</option>
        <option v-for="(label, k) in kinds" :key="k" :value="k">{{ label }}</option>
      </select>
      <label v-if="proof"
        ><input
          type="checkbox"
          v-model="draft.differences"
          true-value="1"
          false-value="0"
        />只看差异</label
      >
      <el-button type="primary" native-type="submit">查询最新</el-button>
    </form>
    <p v-if="error" role="alert" class="warn">{{ error }}</p>
    <p v-else-if="!data">正在读取{{ proof ? '核账' : '观测' }}记录…</p>
    <p v-else-if="!data.configured">尚未绑定离线运行批次</p>
    <template v-else>
      <p v-if="proof">
        批次 {{ data.run }} · 原回执 {{ data.confirmed }} / {{ data.segments }} 段 · 此筛选
        {{ data.total }} 行 · 差异 {{ data.differences }} 行
        <strong v-if="data.frozen" class="warn">未决冻结，仅可核对原回执</strong>
        <a
          v-if="
            session.can('funds.export') && session.can('accounts.export') && (data.total ?? 0) <= 20000
          "
          :href="download"
          >导出当前筛选</a
        >
      </p>
      <p v-else>
        批次 {{ data.run }} · 采样序号 {{ data.cut }} · {{ timestamp(data.at) }} 北京时间
        <strong v-if="data.stale" class="warn">历史或已过期</strong>
      </p>
      <p v-if="proof && data.summary?.basis === 'segment_projection'">
        全批次分段汇总 · 委托 {{ data.summary.orders }} 笔 · 成交记录 {{ data.summary.fills }} 条 ·
        回执未知 {{ data.summary.unknown }} 段 · 回执冲突 {{ data.summary.conflicts }} 段 ·
        在途冻结 {{ data.summary.frozen_lots }} 手 · 未决成交 {{ data.summary.unsettled_lots }} 手
      </p>
      <p v-else-if="proof" class="warn">此批次无分段汇总，仍可核对原始明细。</p>
      <p v-if="data.issues && Object.keys(data.issues).length" role="status" class="warn">
        <span v-for="(n, k) in data.issues" :key="k">{{ k }} × {{ n }}　</span>
      </p>
      <div class="window">
        <table :aria-label="proof ? '独立核账明细' : '观测事件明细'">
          <thead>
            <tr>
              <th>序号 / 代</th>
              <th>交易日</th>
              <th>账户</th>
              <th>场所 / 合约</th>
              <th>事件</th>
              <th v-if="proof">归档截止 / 回执 / 比对</th>
              <th>委托 / 成交</th>
              <th>内容</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="row in data.items" :key="data.run + '/' + row.sequence">
              <td>{{ row.sequence }} / {{ row.generation }}</td>
              <td>{{ row.day }}</td>
              <td v-if="row.kind === 'correction'">
                {{ (proof ? row.account : row.resolved_account) || '未解析' }}
              </td>
              <td v-else>{{ row.account || '—' }}</td>
              <td>{{ row.venue || '—' }} / {{ row.instrument || '—' }}</td>
              <td>{{ kinds[row.kind] }}</td>
              <td v-if="proof">
                {{ row.cut || '—' }} / {{ receipts[row.receipt ?? ''] || '—' }} /
                {{ comparison[row.comparison ?? ''] }}
              </td>
              <td>{{ row.order || '—' }} / {{ row.execution || '—' }}</td>
              <td>
                {{ describe(row) }}
                <div v-if="proof && row.kind === 'correction'" class="muted">
                  无封存目标 · 会话 {{ row.venue_session || '—' }} · 策略簿 {{ row.book || '—' }}<br />
                  来源序号 {{ row.source_sequence || '—' }} · 观测序号 {{ row.observed_sequence || '—' }}
                </div>
              </td>
            </tr>
          </tbody>
        </table>
      </div>
      <p v-if="!data.items.length">此筛选范围无{{ proof ? '核账' : '观测' }}记录</p>
      <div class="toolbar">
        <el-button :disabled="!cursors.length" @click="cursors.pop()">上一页</el-button
        ><span>第 {{ cursors.length + 1 }} 页</span
        ><el-button :disabled="!data.more" @click="next">下一页</el-button>
      </div>
    </template>
  </section>
</template>
<style scoped>
.window {
  overflow: auto;
  max-height: 52vh;
  margin: 12px 0;
  font-variant-numeric: tabular-nums;
}
table {
  border-collapse: collapse;
  width: 100%;
  white-space: nowrap;
}
th,
td {
  text-align: left;
  padding: 6px 10px;
  border-bottom: 1px solid var(--line);
}
th {
  position: sticky;
  top: 0;
  background: var(--el-bg-color);
}
form {
  flex-wrap: wrap;
}
input,
select {
  color: inherit;
  border: 1px solid var(--el-border-color);
  border-radius: 4px;
  max-width: 100%;
  background: var(--el-bg-color);
  padding: 7px;
}
</style>
