<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { BarChart3, ChartNoAxesCombined, Table2 } from '@lucide/vue'
import {
  display,
  drill,
  label,
  numeric,
  points,
  type Kind,
  type Query,
  type Result,
  type Row,
} from './model'
import ReportChart from './ReportChart.vue'

const props = defineProps<{ query: Query; kind: Kind; result?: Result; error: string; dirty: boolean }>()
defineEmits<{ drill: [query: Query]; page: [page: number]; refresh: [] }>()
const layouts = { bar: '柱状图', line: '折线图', none: '仅表格' }
const icons = { bar: BarChart3, line: ChartNoAxesCombined, none: Table2 }
const layout = shallowRef<keyof typeof layouts>('bar')
const metric = shallowRef(props.kind.defaultMetric)
const selected = shallowRef<Row>()
const currency = shallowRef('')
const metricInfo = computed(() => props.kind.metrics.find((m) => m.key === metric.value))
const currencies = computed(() =>
  props.query.groups.includes('currency')
    ? [...new Set(props.result?.items.map((r) => r.currency).filter(Boolean))]
    : [],
)
const series = computed(() =>
  points(props.query, props.result?.items ?? [], metric.value, currency.value),
)
const columns = computed(
  () =>
    props.result?.columns ?? [
      ...props.kind.dimensions.filter((col) => props.query.groups.includes(col.key)),
      ...props.kind.metrics,
    ],
)
watch(
  () => props.result,
  () => {
    selected.value = undefined
    if (props.result && !currencies.value.includes(currency.value))
      currency.value = currencies.value[0] ?? ''
  },
  { immediate: true },
)
</script>
<template>
  <section class="panel">
    <div class="bar inset">
      <h2>{{ kind.label }}{{ query.detail ? '明细' : '汇总' }}</h2>
      <span class="muted">{{ query.from }} 至 {{ query.to }}</span>
      <span v-if="result" class="muted">共 {{ result.total }} 条</span>
      <span class="grow" />
      <template v-if="!query.detail && kind.metrics.length">
        <select v-model="metric" class="entry" aria-label="图表指标">
          <option v-for="col in kind.metrics" :key="col.key" :value="col.key">{{ label(col) }}</option>
        </select>
        <select v-if="currencies.length > 1" v-model="currency" aria-label="图表币种" class="entry">
          <option v-for="code in currencies" :key="code" :value="code">{{ code }}</option>
        </select>
        <div class="modes" role="group" aria-label="图表类型">
          <button
            v-for="(text, key) in layouts"
            :key="key"
            type="button"
            :aria-label="text"
            :aria-pressed="layout === key"
            :title="text"
            @click="layout = key"
          >
            <component :is="icons[key]" :size="16" />
          </button>
        </div>
      </template>
    </div>
    <template v-if="!query.detail && layout !== 'none' && result?.total && metricInfo">
      <ReportChart :points="series" :label="label(metricInfo)" :line="layout === 'line'" />
      <p class="hint chart-caption">
        图表仅展示本页{{ currency ? ' · ' + currency : '' }}，缺失值留空。{{ metricInfo.note }}
      </p>
    </template>
    <p v-if="result?.note || kind.note" class="hint soft">{{ result?.note || kind.note }}</p>
    <div class="scroll">
      <table :aria-label="kind.label + (query.detail ? '明细' : '汇总')">
        <thead>
          <tr>
            <th>查看</th>
            <th
              v-for="col in columns"
              :key="col.key"
              :title="col.note"
              :class="{ numeric: numeric(kind, col.key) }"
            >
              {{ label(col) }}
            </th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="(row, i) in result?.items" :key="i">
            <td>
              <button class="link" @click="selected = row">详情</button>
              <button
                v-if="!query.detail"
                class="link"
                :disabled="dirty || !drill(query, row)"
                @click="$emit('drill', drill(query, row)!)"
              >
                下钻
              </button>
            </td>
            <td
              v-for="col in columns"
              :key="col.key"
              :class="{
                numeric: numeric(kind, col.key),
                code: col.key === 'account',
                muted: !row[col.key],
              }"
            >
              {{ display(kind, col.key, row[col.key]) }}
            </td>
          </tr>
        </tbody>
      </table>
    </div>
    <div v-if="error" role="alert" class="negative empty">
      {{ error }} <button class="link" :disabled="dirty" @click="$emit('refresh')">重新查询</button>
    </div>
    <p v-else-if="!result" role="status" class="empty">正在查询报表…</p>
    <p v-else-if="!result.total" class="empty" role="status">当前条件没有匹配数据，统计不可用</p>
    <div v-else class="pager">
      <span>第 {{ result.page }} 页 · 同一版本内翻页</span>
      <el-pagination
        size="small"
        :disabled="dirty"
        :pager-count="5"
        :current-page="result.page"
        :page-size="result.size"
        :total="result.total"
        layout="prev,pager,next"
        @current-change="(value: number) => $emit('page', value)"
      />
    </div>
    <el-dialog
      v-if="selected"
      append-to-body
      :model-value="true"
      :title="kind.label + ' · 行详情'"
      width="min(600px,94vw)"
      @close="selected = undefined"
    >
      <p class="hint">
        {{ query.from }} 至 {{ query.to }} · {{ query.detail ? '底层明细' : '分组汇总' }}
      </p>
      <dl>
        <template v-for="col in columns" :key="col.key">
          <dt>
            {{ label(col) }} <small v-if="col.note" class="muted">{{ col.note }}</small>
          </dt>
          <dd>{{ display(kind, col.key, selected[col.key]) }}</dd>
        </template>
      </dl>
      <template #footer><el-button @click="selected = undefined">关闭</el-button></template>
    </el-dialog>
  </section>
</template>
<style scoped>
@import './report.css';
.modes {
  display: flex;
  padding: 3px;
  background: var(--soft);
  border-radius: 7px;
}
.modes button {
  display: grid;
  place-items: center;
  height: 27px;
  width: 36px;
  border-radius: 5px;
  color: var(--muted);
}
.modes button[aria-pressed='true'] {
  background: white;
  color: var(--accent);
  box-shadow: 0 1px 3px #18315620;
}
.chart-caption {
  margin: 0 var(--pad) 12px;
  color: var(--muted);
}
dl {
  display: grid;
  grid-template-columns: minmax(0, 1.3fr) minmax(0, 1fr);
  gap: 12px;
  margin: 14px 0 0;
}
dt,
dd {
  overflow-wrap: anywhere;
}
dt small {
  display: block;
  line-height: 1.5;
}
dd {
  text-align: right;
  color: var(--ink);
  margin: 0;
  font-variant-numeric: tabular-nums;
}
.link:disabled {
  opacity: 0.5;
  cursor: default;
}
</style>
