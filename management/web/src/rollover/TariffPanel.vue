<script setup lang="ts">
import { decimalLabel, type Tariffs } from './ledger'
defineProps<{ rates: Tariffs; expanded?: boolean }>()
const metrics = {
  fillPrice: '模拟成交价',
  riskMargin: '盘中保证金 / 手',
  openFee: '开仓手续费 / 手',
  closeTodayFee: '平今手续费 / 手',
  closeYesterdayFee: '平昨手续费 / 手',
  mark: '结算价',
  settlementMargin: '结算保证金 / 手',
} as const
</script>
<template>
  <details class="tariffs" :open="expanded">
    <summary>
      费率快照　<span
        >{{ rates.current.account }} · {{ rates.current.contract }} · {{ rates.current.currency }}</span
      >
    </summary>
    <p v-if="rates.current.opening" class="muted">
      模拟初始资金　{{ decimalLabel(rates.current.opening) }} {{ rates.current.currency }}
    </p>
    <p class="muted">开仓与平今按日内，平昨与结算保证金按隔夜。整仓保证金按总额取整。</p>
    <table aria-label="当日和下个交易日费率">
      <thead>
        <tr>
          <th>计价项目</th>
          <th>当日<br />{{ rates.current.day }}</th>
          <th>下个交易日<br />{{ rates.next.day }}</th>
        </tr>
      </thead>
      <tbody>
        <tr v-for="(label, key) in metrics" :key="key">
          <th scope="row">{{ label }}</th>
          <td>{{ decimalLabel(rates.current[key]) }}</td>
          <td>
            {{ key === 'mark' || key === 'settlementMargin' ? '—' : decimalLabel(rates.next[key]) }}
          </td>
        </tr>
      </tbody>
    </table>
    <div v-for="t in [rates.current, rates.next]" :key="t.day" class="origin">
      <b>{{ t.day }} · 费率版本</b> <span class="version">{{ t.version }}</span>
      <p v-if="t.priceRevision">结算价版本　{{ t.priceRevision }}</p>
      <p>盘中保证金依据　{{ t.marginSource || '不可用' }}</p>
      <p>开仓手续费依据　{{ t.feeSource || '不可用' }}</p>
    </div>
  </details>
</template>
<style scoped>
.tariffs {
  min-width: 0;
  overflow-wrap: anywhere;
  font-size: 13px;
}
summary {
  color: var(--accent);
  cursor: pointer;
  padding: 6px 0;
  font-weight: 600;
}
summary span {
  color: var(--ink);
  font-weight: 500;
}
table {
  margin: 8px 0;
  width: 100%;
  table-layout: fixed;
  border-collapse: collapse;
  font-variant-numeric: tabular-nums;
}
th,
td {
  padding: 6px 10px;
  border-bottom: 1px solid var(--line);
  text-align: right;
}
th {
  font-weight: 500;
}
thead {
  background: var(--soft);
}
th:first-child {
  text-align: left;
  width: 36%;
}
.origin {
  padding: 5px 0;
}
.origin p {
  margin: 4px 0;
  color: var(--muted);
}
.version {
  font-family: monospace;
  user-select: all;
}
@media (max-width: 520px) {
  th,
  td {
    padding: 6px 3px;
    font-size: 12px;
  }
  .version {
    display: block;
  }
}
</style>
