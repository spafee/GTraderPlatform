<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { timestamp } from '../format'
import { useRead } from '../useRead'
import type { Account } from '../types'
const props = defineProps<{ account: Account }>()
defineEmits<{ close: [] }>()
const tabs = { orders: '委托', fills: '成交', positions: '持仓' }
type Tab = keyof typeof tabs
type TradeSlice = Record<Tab, Record<string, string>[]> & { account: string; asOf: string }
const tab = shallowRef<Tab>('orders')
const columns: Record<Tab, string[]> = {
  orders: ['id', 'time', 'contract', 'side', 'price', 'quantity', 'filled', 'canceled', 'status'],
  fills: ['id', 'orderId', 'time', 'contract', 'side', 'price', 'quantity'],
  positions: ['market', 'contract', 'side', 'quantity', 'avgPrice'],
}
const names: Record<string, string> = {
  id: '编号',
  time: '时间',
  contract: '合约',
  side: '方向',
  price: '价格',
  quantity: '数量',
  filled: '已成交',
  canceled: '已撤',
  status: '状态',
  orderId: '委托编号',
  market: '交易所',
  avgPrice: '成交均价',
}
const { data, error, refresh } = useRead<TradeSlice>(
  computed(() => '/api/trades?account=' + encodeURIComponent(props.account.id)),
)
function related(item?: Record<string, string>) {
  const query = { account: props.account.id, source: 'simulation', day: '2026-12-25' }
  if (!item) return { ...query, kind: tab.value, contract: 'IF2701' }
  if (tab.value === 'positions') return { ...query, kind: 'details', contract: item.contract }
  return { ...query, kind: 'events', order: tab.value === 'orders' ? item.id : item.orderId }
}
</script>
<template>
  <el-drawer
    :model-value="true"
    title="交易明细"
    append-to-body
    size="min(920px,96vw)"
    @closed="$emit('close')"
  >
    <h2>{{ account.name }} · {{ account.id }}</h2>
    <p class="muted">
      仅展示 2026-12-25 管理端合成的 CFFEX · IF2701
      样本，数量单位为手。持仓由样本成交汇总，不代表全账户持仓或资金对账结果。
    </p>
    <div class="toolbar">
      <RouterLink class="link" :to="{ path: '/trading', query: related() }">查看关联交易</RouterLink>
      <RouterLink
        class="link"
        :to="{
          path: '/trading',
          query: { account: account.id, source: 'platform', kind: tab, day: '2026-12-25' },
        }"
        >查询离线平台</RouterLink
      >
      <button v-if="data && !error" type="button" class="link" @click="refresh">刷新样本</button>
    </div>
    <div v-if="error" role="alert">{{ error }} <button class="link" @click="refresh">重试</button></div>
    <template v-else-if="data?.account === account.id">
      <div class="toolbar">
        <button
          v-for="(label, key) in tabs"
          :key="key"
          :class="['btn', { primary: key === tab }]"
          :aria-pressed="key === tab"
          @click="tab = key"
        >
          {{ label }} · {{ data[key].length }}
        </button>
      </div>
      <div class="scroll">
        <table class="num">
          <thead>
            <tr>
              <th>关联</th>
              <th v-for="k in columns[tab]" :key="k">{{ names[k] }}</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="item in data[tab]" :key="item.id || item.contract">
              <td>
                <RouterLink class="link" :to="{ path: '/trading', query: related(item) }">{{
                  tab === 'positions' ? '持仓明细' : '委托追踪'
                }}</RouterLink>
              </td>
              <td v-for="k in columns[tab]" :key="k">{{ item[k] ?? '—' }}</td>
            </tr>
          </tbody>
        </table>
      </div>
      <div v-if="!data[tab].length" class="loading">本账户无该类交易样本</div>
      <p class="muted">
        {{
          data.asOf && data.orders.length
            ? '样本截止 ' + timestamp(data.asOf) + ' 北京时间'
            : '样本截止不可用'
        }}
      </p>
    </template>
    <p v-else role="status">加载交易样本…</p>
  </el-drawer>
</template>
<style scoped>
h2 {
  overflow-wrap: anywhere;
}
p,
.toolbar {
  margin: 16px 0;
}
table {
  width: 100%;
  border-collapse: collapse;
  white-space: nowrap;
  text-align: right;
  font-size: 13px;
}
th {
  font-weight: 500;
  background: var(--soft);
  color: var(--muted);
}
td,
th {
  height: 37px;
  padding: 0 10px;
  border-bottom: 1px solid var(--line);
}
td:first-child,
th:first-child {
  text-align: left;
}
</style>
