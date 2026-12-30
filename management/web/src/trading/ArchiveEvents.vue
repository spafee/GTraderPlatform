<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { useRead } from '../useRead'
import { timestamp } from '../format'

const props = defineProps<{ hosts: string[] }>()
const labels = {
  submit: '委托',
  accepted: '已受理',
  fill: '成交',
  cancel_request: '撤单申请',
  cancelled: '已撤',
  rejected: '拒绝',
}
const states = { observing: '采集中', stale: '超过 30 秒未更新', ended: '归档读取结束' }
type Row = {
  ordinal: number
  kind: keyof typeof labels
  account: string
  order: string
  instrument: string
  side: 'buy' | 'sell'
  lots: string
  ticks: string
  execution: string
  lane: string
}
type Snapshot = {
  host: string
  page: {
    run: string
    rows: number
    orders: number
    fills: number
    state: keyof typeof states
    updated: string
    items: Row[]
    next: number
  }
}
const open = shallowRef(false)
const host = shallowRef(props.hosts[0])
const before = shallowRef(0)
const url = computed(() =>
  open.value && host.value && props.hosts.includes(host.value)
    ? '/api/monitor/archive-events?host=' + encodeURIComponent(host.value) + '&before=' + before.value
    : '',
)
const { data, error, refresh } = useRead<Snapshot>(url, true, 8000)
const view = computed(() => (data.value?.host === host.value ? data.value?.page : undefined))
watch([view, url, error], ([current, path, failed], _, cleanup) => {
  if (!path || before.value || (!current && !failed) || current?.state === 'ended') return
  const timer = window.setTimeout(refresh, 3000)
  cleanup(() => window.clearTimeout(timer))
})
function show() {
  before.value = 0
  open.value = true
}
function latest() {
  if (before.value) before.value = 0
  else refresh()
}
</script>
<template>
  <el-button @click="show">持续交易逐笔</el-button>
  <el-dialog v-if="open" v-model="open" title="持续交易逐笔" width="min(1120px,96vw)" top="4vh">
    <div class="toolbar">
      <label
        >测试服务器
        <select v-model="host" aria-label="测试服务器" @change="before = 0">
          <option v-for="name in hosts" :key="name" :value="name">{{ name }}</option>
        </select></label
      >
      <button @click="latest">回到最新</button>
      <button :disabled="!view?.next" @click="before = view?.next ?? 0">更早记录</button>
    </div>
    <p>
      只读观测 ·
      主副归档一致的逐笔记录，未经封段核账，不计入资金与持仓。序号含行情等其他记录。仅统计已提交委托和已应用的成交回报，不含内部撮合和更正。
    </p>
    <p v-if="error" class="negative" role="alert">{{ error }}</p>
    <template v-else-if="view">
      <p role="status">
        批次 {{ view.run }} · {{ before ? '历史快照' : states[view.state] }} ·
        {{ timestamp(view.updated) }} 北京时间
      </p>
      <p>
        截至归档序号 {{ view.rows }} · 累计委托 {{ view.orders }} 笔 · 成交 {{ view.fills }} 笔 ·
        {{ before ? '历史分页' : view.state === 'ended' ? '最后记录' : '每 3 秒刷新' }}
      </p>
      <div class="stream">
        <table aria-label="持续交易记录">
          <thead>
            <tr>
              <th>归档序号</th>
              <th>类型</th>
              <th>账户</th>
              <th>合约</th>
              <th>委托号</th>
              <th>成交号</th>
              <th>方向</th>
              <th>手数</th>
              <th>价格（跳）</th>
              <th>通道</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="r in view.items" :key="r.ordinal">
              <td>{{ r.ordinal }}</td>
              <td>{{ labels[r.kind] }}</td>
              <td>{{ r.account }}</td>
              <td>{{ r.instrument }}</td>
              <td>{{ r.order }}</td>
              <td>{{ r.execution || '—' }}</td>
              <td>{{ r.side === 'buy' ? '买' : '卖' }}</td>
              <td>{{ r.lots || '—' }}</td>
              <td>{{ r.ticks || '—' }}</td>
              <td>{{ r.lane }}</td>
            </tr>
          </tbody>
        </table>
        <p v-if="!view.items.length">本段没有委托或回报记录。</p>
      </div>
    </template>
    <p v-else role="status">正在读取归档…</p>
  </el-dialog>
</template>
<style scoped>
.stream {
  overflow: auto;
  max-height: 52vh;
  font-variant-numeric: tabular-nums;
}
.stream table {
  width: 100%;
  white-space: nowrap;
}
.stream th {
  position: sticky;
  top: 0;
  background: var(--el-bg-color);
}
</style>
