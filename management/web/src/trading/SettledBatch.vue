<script setup lang="ts">
import { computed, watch } from 'vue'
import { useRead } from '../useRead'
import { timestamp } from '../format'
import { amount } from '../funds/model'

const props = defineProps<{ hosts: string[]; page: string }>()
const host = defineModel<string>('host', { required: true })
const states = { pending: '待核验', frozen: '已冻结', verified: '已核验' }
const columns = {
  opening: '期初余额',
  balance: '余额',
  available: '可用',
  margin: '保证金',
  fee: '手续费',
  turnover: '成交额',
  lots: '成交量（手）',
}
type Account = Record<keyof typeof columns, string> & {
  account: string
  currency: string
  decimals: number
}
type Batch = {
  host: string
  run: string
  state: keyof typeof states
  updated: string
  settlement?: {
    day: string
    rows: number
    orders: number
    fills: number
    consumer: string
    generation: string
    accounts: Account[]
    positions: { account: string; venue: string; instrument: string; lots: string }[]
  }
}
const positions = computed(() => props.page === 'trading')
const title = computed(() =>
  positions.value ? '封段持仓' : props.page === 'settlement' ? '封段结算' : '封段资金',
)
const url = computed(() =>
  host.value && props.hosts.includes(host.value)
    ? '/api/monitor/settled-batch?host=' + encodeURIComponent(host.value)
    : '',
)
const { data, error, refresh } = useRead<Batch>(url, true, 8000)
watch([data, error, url], ([reply, failed, path], _, cleanup) => {
  if (!path || (!reply && !failed)) return
  const timer = window.setTimeout(refresh, 3000)
  cleanup(() => window.clearTimeout(timer))
})
const batch = computed(() => {
  const reply = data.value
  if (
    !reply?.run ||
    reply.host !== host.value ||
    !Object.hasOwn(states, reply.state) ||
    !Number.isFinite(Date.parse(reply.updated))
  )
    return
  return reply
})
const integer = (value: unknown) => typeof value === 'string' && /^-?\d+$/.test(value)
const fields = Object.keys(columns) as (keyof typeof columns)[]
function validAccount(row: Account) {
  return (
    row?.account &&
    row.currency &&
    Number.isSafeInteger(row.decimals) &&
    row.decimals >= 0 &&
    fields.every((key) => integer(row[key]))
  )
}
const settlement = computed(() => {
  const s = batch.value?.settlement
  if (
    batch.value?.state !== 'verified' ||
    !s ||
    !/^\d{8}$/.test(s.day) ||
    !s.consumer ||
    !s.generation ||
    ![s.rows, s.orders, s.fills].every((n) => Number.isSafeInteger(n) && n >= 0) ||
    !Array.isArray(s.accounts) ||
    !s.accounts.length ||
    !s.accounts.every(validAccount) ||
    !Array.isArray(s.positions) ||
    !s.positions.every((row) => row?.account && row.venue && row.instrument && integer(row.lots))
  )
    return
  return s
})
</script>
<template>
  <section class="panel batch" :aria-label="'持续交易 · ' + title">
    <div class="toolbar">
      <h2>持续交易 · {{ title }}</h2>
      <span
        v-if="batch && (batch.state !== 'verified' || settlement)"
        :class="settlement ? 'positive' : 'warn'"
        role="status"
        >{{ states[batch.state] }}</span
      >
      <span class="grow" />
      <label
        >来源主机
        <select v-model="host">
          <option v-for="name in hosts" :key="name" :value="name">{{ name }}</option>
        </select>
      </label>
    </div>
    <p class="muted">独立模拟批次 · 只读，不并入下方账簿 · 每 3 秒刷新</p>
    <p v-if="error || !url || (data && !batch)" class="negative" role="alert">
      批次不可用 · {{ error || '请核对来源与批次' }}
    </p>
    <template v-else-if="batch">
      <p>批次 {{ batch.run }} · {{ timestamp(batch.updated) }} 北京时间</p>
      <template v-if="settlement">
        <p>
          交易日 {{ settlement.day }} · 归档 {{ settlement.rows }} 条 · 委托 {{ settlement.orders }} 笔 ·
          成交 {{ settlement.fills }} 笔
        </p>
        <p v-if="page === 'settlement'">
          结算消费者 {{ settlement.consumer }} · 代次 {{ settlement.generation }}
        </p>
        <div v-if="positions" class="scroll">
          <table v-if="settlement.positions.length" aria-label="封段持仓">
            <thead>
              <tr>
                <th>账户</th>
                <th>市场</th>
                <th>合约</th>
                <th>持仓（手）</th>
              </tr>
            </thead>
            <tbody>
              <tr
                v-for="row in settlement.positions"
                :key="JSON.stringify([row.account, row.venue, row.instrument])"
              >
                <td>{{ row.account }}</td>
                <td>{{ row.venue }}</td>
                <td>{{ row.instrument }}</td>
                <td>{{ amount(row.lots) }}</td>
              </tr>
            </tbody>
          </table>
          <p v-else>本批次没有持仓记录。</p>
        </div>
        <template v-else>
          <p class="muted">金额为币种原始最小单位</p>
          <div class="scroll">
            <table :aria-label="title">
              <thead>
                <tr>
                  <th>账户</th>
                  <th>币种</th>
                  <th>小数位</th>
                  <th v-for="(label, key) in columns" :key="key">{{ label }}</th>
                </tr>
              </thead>
              <tbody>
                <tr
                  v-for="row in settlement.accounts"
                  :key="JSON.stringify([row.account, row.currency])"
                >
                  <td>{{ row.account }}</td>
                  <td>{{ row.currency }}</td>
                  <td>{{ row.decimals }}</td>
                  <td v-for="(_, key) in columns" :key="key">{{ amount(row[key]) }}</td>
                </tr>
              </tbody>
            </table>
          </div>
        </template>
      </template>
      <p v-else :class="batch.state === 'verified' ? 'negative' : 'warn'">本批次结算数据不可用。</p>
    </template>
    <p v-else role="status">正在读取批次…</p>
  </section>
</template>
<style scoped>
.batch {
  margin-bottom: var(--gap);
  padding: 12px var(--pad);
  overflow-wrap: anywhere;
  font-size: 13px;
}
.batch p {
  margin-top: 5px;
}
.batch select {
  max-width: 54vw;
  background: var(--paper);
  border: 1px solid var(--line);
  border-radius: 6px;
  padding: 5px;
}
.scroll {
  max-height: 32vh;
  margin-top: 8px;
}
.batch table {
  width: 100%;
  white-space: nowrap;
  border-spacing: 0;
}
.batch td,
.batch th {
  padding: 6px 10px;
  border-bottom: 1px solid var(--line);
  text-align: right;
}
.batch th {
  position: sticky;
  top: 0;
  background: var(--soft);
  color: var(--text);
}
.batch :is(td, th):first-child {
  text-align: left;
}
</style>
