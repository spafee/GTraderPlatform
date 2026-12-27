<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { useRead } from '../useRead'
import { useSession } from '../session'
import { downloadFile } from '../shared/download'
import { errorText } from '../api'
import { difference } from '../settlement/trialDiff'
import { completeStatement, decimalLabel, type DailyStatement } from './ledger'
import { changeLabel } from './revision'
import { portfolioEndpoint, type Ledger } from './portfolio'
import { timestamp } from '../format'

interface Line {
  version: string
  mark: string
  rate: string
  job: string
  posted: boolean
  at: string
  bill: DailyStatement
  delta?: DailyStatement
}
interface Report {
  stream: string
  market: string
  account: string
  contract: string
  currency: string
  day: string
  run: string
  items: Line[]
  snapshot: string
}
const props = defineProps<{ row: Ledger }>()
defineEmits<{ close: [] }>()
const session = useSession()
const url = computed(
  () =>
    portfolioEndpoint +
    '/versions?' +
    new URLSearchParams({ stream: props.row.stream, day: props.row.day }),
)
const { data, error } = useRead<Report>(url)
const report = computed(() => {
  const r = data.value
  if (
    !r ||
    !r.snapshot ||
    !['stream', 'market', 'account', 'contract', 'currency', 'day'].every(
      (k) => r[k as keyof Report] === props.row[k as keyof Ledger],
    ) ||
    !Array.isArray(r.items) ||
    !r.items.length ||
    !r.items.at(-1)?.posted ||
    r.items.at(-1)?.version !== props.row.version
  )
    return
  if (
    !r.items.every((line, i) => {
      if (
        line.version !== String(i + 1) ||
        !completeStatement(line.bill) ||
        !line.rate ||
        !line.mark ||
        (line.posted && !line.at)
      )
        return false
      if (!i) return !line.delta
      const d = line.delta
      return (
        line.posted &&
        line.job &&
        d &&
        completeStatement(d) &&
        (Object.keys(line.bill) as (keyof DailyStatement)[]).every(
          (k) => difference(r.items[i - 1].bill[k], line.bill[k]) === difference('0', d[k]),
        )
      )
    })
  )
    return
  return r
})
const fields = {
  closingLots: '结存手数',
  holdingPnl: '持仓盈亏',
  closePnl: '平仓盈亏',
  fee: '手续费',
  margin: '保证金',
  balance: '结算余额',
  available: '可用资金',
} as const
const busy = shallowRef(false)
const issue = shallowRef('')
const selected = shallowRef('')
const current = computed(
  () => report.value?.items.find((x) => x.version === selected.value) ?? report.value?.items.at(-1),
)
async function save() {
  if (!report.value || busy.value) return
  busy.value = true
  try {
    await downloadFile(
      url.value + '&export=1&snapshot=' + encodeURIComponent(report.value.snapshot),
      report.value.stream + '-' + report.value.day + '.csv',
    )
  } catch (e) {
    issue.value = errorText(e)
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    width="min(800px,96vw)"
    top="5vh"
    title="结算版本对比"
    @close="$emit('close')"
  >
    <p class="meta">
      {{ row.day }} · {{ row.market }} / {{ row.contract }} · {{ row.account }} · {{ row.currency }}
    </p>
    <template v-if="report && current">
      <div class="toolbar">
        <label
          >版本
          <select v-model="selected" aria-label="查看结算版本">
            <option value="">最新 · V{{ row.version }}</option>
            <option v-for="v in report.items" :key="v.version" :value="v.version">
              V{{ v.version }} · {{ v.job ? '更正 #' + v.job : '原结算' }}
            </option>
          </select></label
        >
        <button
          v-if="
            ['accounts.export', 'funds.export', 'settlement.export', 'report.export'].every((p) =>
              session.can(p),
            )
          "
          class="btn"
          :disabled="busy || !!issue"
          @click="save"
        >
          导出全部版本
        </button>
      </div>
      <p class="meta">
        批次 #{{ report.run }} · 结算价 {{ current.mark }} · 费率版本 {{ current.rate }}<br />{{
          current.posted ? '上场确认 ' + timestamp(current.at) : '仅存档，原版未上场'
        }}
      </p>
      <div class="scroll">
        <table aria-label="结算版本差额">
          <thead>
            <tr>
              <th>项目</th>
              <th>原结算</th>
              <th>V{{ current.version }}</th>
              <th>较上一版</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="(name, key) in fields" :key="key">
              <th>{{ name }}</th>
              <td>{{ decimalLabel(report.items[0].bill[key]) }}</td>
              <td>{{ decimalLabel(current.bill[key]) }}</td>
              <td>{{ current.delta ? changeLabel(current.delta[key]) : '—' }}</td>
            </tr>
          </tbody>
        </table>
      </div>
      <p v-if="issue" class="warn" role="alert">{{ issue }}</p>
    </template>
    <p v-else role="status">
      {{ error || (data ? '版本与账簿不一致，请关闭后刷新。' : '正在逐版核对…') }}
    </p>
  </el-dialog>
</template>
<style scoped>
.meta {
  overflow-wrap: anywhere;
  line-height: 1.7;
  margin: 8px 0;
}
.toolbar {
  display: flex;
  justify-content: space-between;
  gap: 8px;
  flex-wrap: wrap;
}
.scroll {
  overflow: auto;
}
table {
  width: 100%;
  border-collapse: collapse;
  white-space: nowrap;
  font-variant-numeric: tabular-nums;
}
td,
th {
  text-align: right;
  padding: 7px 10px;
  border-bottom: 1px solid var(--line, #dce3ea);
}
th:first-child {
  text-align: left;
}
@media (max-width: 500px) {
  td,
  th {
    font-size: 12px;
    padding: 6px 4px;
  }
}
</style>
