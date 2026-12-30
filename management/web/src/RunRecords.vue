<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { useRoute } from 'vue-router'
import { useRead } from './useRead'
import { timestamp } from './format'
import { useSession } from './session'
import TelemetryPanel from './monitor/TelemetryPanel.vue'
const props = defineProps<{ page: string }>()
const route = useRoute()
const session = useSession()
const tabs = {
  funds: '分段资金',
  capital: '资金比对',
  fifo: '持仓比对',
  position: '持仓',
  order: '委托',
  fill: '原始成交',
  effective: '更正后成交',
}
type Kind = keyof typeof tabs
const columns: Record<Kind, Record<string, string>> = {
  capital: {
    balance: '余额',
    oms_lots: '委托成交量',
    effective_lots: '有效成交量',
    fee_delta: '手续费差额',
    margin_delta: '保证金差额',
    available_delta: '可用差额',
  },
  fifo: {
    venue: '市场',
    instrument: '合约',
    lots: '段内持仓',
    net_lots: '回演净量',
    closed: '平仓量',
    signed_basis: '带符号成本',
  },
  funds: {
    opening: '期初',
    balance: '余额',
    available: '可用',
    used_margin: '占用保证金',
    frozen_margin: '冻结保证金',
    frozen_fees: '冻结手续费',
    fee: '手续费',
    filled: '成交量',
    working: '在途量',
  },
  position: { venue: '市场', instrument: '合约', lots: '数量' },
  order: {
    venue: '市场',
    instrument: '合约',
    order: '委托号',
    internal: '内部量',
    external: '外部量',
    reserved: '预留',
    withdrawn: '撤回',
    rejected: '拒绝',
    cancelled: '撤销',
  },
  fill: {
    venue: '市场',
    instrument: '合约',
    order: '委托号',
    execution: '成交号',
    order_lots: '委托量',
    lots: '成交量',
    ticks: '成交价',
  },
  effective: {
    venue: '市场',
    instrument: '合约',
    order: '委托号',
    execution: '成交号',
    original: '原始量',
    original_ticks: '原始价',
    lots: '生效量',
    ticks: '生效价',
  },
}
const kind = ref<Kind>(props.page === 'trading' ? 'order' : 'funds')
const account = ref(String(route.query.q ?? ''))
const term = ref('')
const cursor = ref({ after: 0, cut: '' })
function reset() {
  cursor.value = { after: 0, cut: '' }
}
watch(
  () => route.query.q,
  (q) => {
    account.value = String(q ?? '')
  },
)
watch([kind, account, term], reset, { flush: 'sync' })
const url = computed(
  () =>
    '/api/run/records?' +
    new URLSearchParams({
      kind: kind.value,
      account: account.value,
      term: term.value,
      after: String(cursor.value.after),
      cut: cursor.value.cut,
    }),
)
type Result = {
  run: string
  checkedAt: string
  frozen: boolean
  items: { record: Record<string, string>; comparison: string }[]
  next: number
  cut: string
}
const { data, error, refresh } = useRead<Result>(url)
const comparison: Record<string, string> = {
  independent: '独立回演',
  unknown: '未确认',
  matched: '相符',
  missing: '缺少观测',
  mismatch: '不一致',
  duplicate: '重复',
}
function reload() {
  reset()
  refresh()
}
</script>
<template>
  <TelemetryPanel v-if="page === 'home' && session.can('monitor.read')" />
  <section class="panel records">
    <h2>交易进程核账明细</h2>
    <div class="filters">
      <el-select v-model="kind" aria-label="明细类型" style="width: 155px"
        ><el-option v-for="(label, key) in tabs" :key="key" :value="key" :label="label"
      /></el-select>
      <el-input
        v-model.trim="account"
        clearable
        placeholder="全部授权账户"
        aria-label="账户号"
        style="width: 180px"
      />
      <el-input
        v-model.trim="term"
        clearable
        placeholder="全部交易段"
        aria-label="交易段号"
        style="width: 150px"
      />
      <el-button @click="reload">刷新首屏</el-button>
    </div>
    <p class="muted">
      按交易段独立核算，不跨段累加。金额为币种最小单位，价格为最小变动价位的倍数。持仓为该段投影。
    </p>
    <p v-if="error" role="alert">{{ error }}</p>
    <template v-else-if="data">
      <p>
        批次 {{ data.run }} · 核账时间 {{ timestamp(data.checkedAt) }} ·
        <strong :class="{ negative: data.frozen }">{{
          data.frozen ? '存在未决，保留冻结' : '批次回执已确认，资金和持仓请分别查看比对结果'
        }}</strong>
      </p>
      <div class="scroll">
        <table>
          <thead>
            <tr>
              <th>交易日</th>
              <th>交易段</th>
              <th>账户</th>
              <th v-for="(label, key) in columns[kind]" :key="key">{{ label }}</th>
              <th>截止</th>
              <th>回执</th>
              <th>比对</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="({ record: r, comparison: state }, i) in data.items" :key="i">
              <td>{{ r.day }}</td>
              <td>{{ r.term }}</td>
              <td>{{ r.account }}</td>
              <td v-for="(_, key) in columns[kind]" :key="key">{{ r[key] ?? '—' }}</td>
              <td>{{ r.cut }}</td>
              <td>{{ r.receipt === 'confirmed' ? '已确认' : (r.receipt ?? '未知') }}</td>
              <td>{{ comparison[state] ?? state }}</td>
            </tr>
          </tbody>
        </table>
      </div>
      <p v-if="!data.items.length">当前权限和筛选条件下没有已核账记录</p>
      <el-button v-if="data.next" @click="cursor = { after: data.next, cut: data.cut }"
        >下一页</el-button
      >
    </template>
    <p v-else role="status">读取核账记录中…</p>
  </section>
</template>
<style scoped>
.records {
  padding: 20px;
  margin-top: 14px;
}
.filters {
  display: flex;
  gap: 10px;
  flex-wrap: wrap;
  margin: 16px 0;
}
.scroll {
  overflow: auto;
  margin: 16px 0;
}
table {
  width: 100%;
  white-space: nowrap;
  font-variant-numeric: tabular-nums;
}
td,
th {
  text-align: right;
  padding: 12px;
}
.records p {
  line-height: 1.65;
  margin: 8px 0;
}
</style>
