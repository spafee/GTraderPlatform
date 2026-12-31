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
const selected = defineModel<string>('host')
const host = computed({
  get: () => selected.value ?? props.hosts[0],
  set: (value: string) => {
    selected.value = value
  },
})
const cursor = shallowRef<{ before: number; run: string }>()
watch(
  host,
  () => {
    cursor.value = undefined
  },
  { flush: 'sync' },
)
const url = computed(() => {
  if (!open.value || !host.value || !props.hosts.includes(host.value)) return ''
  const query = new URLSearchParams({ host: host.value, before: String(cursor.value?.before ?? 0) })
  if (cursor.value) query.set('run', cursor.value.run)
  return '/api/monitor/archive-events?' + query
})
const { data, error, errorStatus, refresh } = useRead<Snapshot>(url, true, 8000)
const view = computed(() => {
  const page = data.value?.page
  if (data.value?.host !== host.value || !page?.run || (cursor.value && page.run !== cursor.value.run))
    return
  return page
})
watch([data, url, error], ([current, path, failed], _, cleanup) => {
  if (!path || (!current && !failed)) return
  if (cursor.value) {
    if (errorStatus.value === 409 || (current && !view.value)) cursor.value = undefined
    return
  }
  const timer = window.setTimeout(refresh, 3000)
  cleanup(() => window.clearTimeout(timer))
})
function show() {
  cursor.value = undefined
  open.value = true
}
function earlier() {
  const page = view.value
  if (page && page.next > 0) cursor.value = { before: page.next, run: page.run }
}
function latest() {
  if (cursor.value) cursor.value = undefined
  else refresh()
}
</script>
<template>
  <el-button @click="show">持续交易逐笔</el-button>
  <el-dialog v-if="open" v-model="open" title="持续交易逐笔" width="min(1120px,96vw)" top="4vh">
    <div class="toolbar">
      <label
        >测试服务器
        <select v-model="host" aria-label="测试服务器">
          <option v-for="name in hosts" :key="name" :value="name">{{ name }}</option>
        </select></label
      >
      <button @click="latest">回到最新</button>
      <button :disabled="!view?.next" @click="earlier">更早记录</button>
    </div>
    <p>
      只读观测 ·
      主副归档一致的逐笔记录，未经封段核账，不计入资金与持仓。序号含行情等其他记录。仅统计已提交委托和已应用的成交回报，不含内部撮合和更正。
    </p>
    <p v-if="error || (data && !view)" class="negative" role="alert">
      {{ error || '归档来源或批次不符，记录不可用' }}
    </p>
    <template v-else-if="view">
      <p role="status">
        批次 {{ view.run }} · {{ cursor ? '历史快照' : states[view.state] }} ·
        {{ timestamp(view.updated) }} 北京时间
      </p>
      <p>
        截至归档序号 {{ view.rows }} · 累计委托 {{ view.orders }} 笔 · 成交 {{ view.fills }} 笔 ·
        {{ cursor ? '历史分页' : '每 3 秒刷新' }}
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
