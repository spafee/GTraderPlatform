<script setup lang="ts">
import { shallowRef } from 'vue'
import { timestamp } from '../format'
import { type Balances, type Balance, amount } from './model'
defineProps<{ data: Balances }>()
const page = defineModel<number>('page', { required: true })
const selected = shallowRef<Balance>()
const details = {
  prevEquity: '上日权益',
  openingBalance: '期初现金余额',
  balance: '当前现金余额',
  equity: '当前权益',
  margin: '持仓保证金',
  frozenMargin: '冻结保证金',
  frozenFee: '冻结手续费',
  held: '资金申请冻结',
  available: '交易可用',
  allocated: '已分配给连续账簿',
  spendable: '可办理扣款',
  fee: '累计手续费',
  realized: '平仓盈亏',
  unrealized: '持仓盈亏',
  pnl: '当日交易盈亏',
}
</script>
<template>
  <div class="scroll">
    <table aria-label="分币种资金">
      <thead>
        <tr>
          <th>币种</th>
          <th>上日权益</th>
          <th>账户权益</th>
          <th>现金余额</th>
          <th>交易可用</th>
          <th>账簿分配</th>
          <th>可办理扣款</th>
          <th>持仓保证金</th>
          <th>冻结保证金</th>
          <th>冻结手续费</th>
          <th>申请冻结</th>
          <th>当日盈亏</th>
          <th>操作</th>
        </tr>
      </thead>
      <tbody>
        <tr v-for="row in data.items" :key="row.currency">
          <td>
            <button class="link" @click="selected = row">{{ row.currency }}</button>
          </td>
          <td>{{ amount(row.prevEquity) }}</td>
          <td>{{ amount(row.equity) }}</td>
          <td>{{ amount(row.balance) }}</td>
          <td class="available">{{ amount(row.available) }}</td>
          <td>{{ amount(row.allocated) }}</td>
          <td>{{ amount(row.spendable) }}</td>
          <td>{{ amount(row.margin) }}</td>
          <td>{{ amount(row.frozenMargin) }}</td>
          <td>{{ amount(row.frozenFee) }}</td>
          <td>{{ amount(row.held) }}</td>
          <td>{{ amount(row.pnl, true) }}</td>
          <td>
            <button class="link" @click="selected = row">明细</button>
            <RouterLink
              class="link"
              :to="{ path: '/ledger', query: { account: row.account, currency: row.currency } }"
              >流水</RouterLink
            >
          </td>
        </tr>
      </tbody>
    </table>
  </div>
  <p v-if="!data.total" role="status" class="loading">该币种尚无余额记录，当前资金不可用。</p>
  <div class="pager">
    <span>可用资金已扣除持仓保证金、冻结保证金、冻结手续费和资金申请冻结。各币种独立列示。</span>
    <el-pagination
      v-if="data.total > data.size"
      v-model:current-page="page"
      size="small"
      :pager-count="5"
      layout="prev,pager,next"
      :total="data.total"
      :page-size="data.size"
    />
  </div>
  <el-dialog
    v-if="selected"
    :model-value="true"
    :title="selected.currency + ' 资金明细'"
    width="min(465px,94vw)"
    append-to-body
    @close="selected = undefined"
  >
    <p class="muted">{{ selected.account }} · {{ data.day }} · v{{ selected.version }}</p>
    <dl>
      <template v-for="(label, key) in details" :key="key"
        ><dt>{{ label }}</dt>
        <dd>{{ amount(selected[key]) }}</dd></template
      >
    </dl>
    <p class="muted">记录时间　{{ timestamp(selected.updatedAt) }} 北京时间</p>
    <template #footer><el-button @click="selected = undefined">关闭</el-button></template>
  </el-dialog>
</template>
<style scoped>
@import '../operations/table.css';
.scroll :is(th, td):not(:first-child) {
  text-align: right;
}
.available {
  font-weight: 600;
}
.link + .link {
  margin-left: 12px;
}
dl {
  display: grid;
  grid-template-columns: auto minmax(0, 1fr);
  gap: 10px 16px;
}
dt {
  color: var(--muted);
}
dd {
  font-variant-numeric: tabular-nums;
  text-align: right;
  margin: 0;
  overflow-wrap: anywhere;
  color: var(--ink);
}
</style>
