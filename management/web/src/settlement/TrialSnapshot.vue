<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import {
  amountKeys,
  columns,
  measures,
  notes,
  show,
  tables,
  type Statement,
  type Table,
  type Detail,
} from './trial'
import { compare } from './trialDiff'

const props = defineProps<{ statement: Statement; previous?: Detail; compareFirst?: boolean }>()
const current = shallowRef<Table | 'changes'>(props.compareFirst ? 'changes' : 'checks')
const page = shallowRef(1)
const filter = shallowRef('')
const changes = computed(() =>
  props.previous ? compare(props.previous.statement, props.statement) : [],
)
const headers = computed(() =>
  current.value === 'changes'
    ? {
        section: '类别',
        record: '记录',
        field: '项目',
        before: '对比批次',
        after: '当前试算',
        change: '差额',
      }
    : columns[current.value],
)
const items = computed<Record<string, string>[]>(() => {
  const list =
    current.value === 'changes'
      ? changes.value.map((change) => ({ ...change }))
      : props.statement[current.value]
  const query = filter.value.trim().toLowerCase()
  return query
    ? list.filter((row) =>
        Object.entries(row).some(
          ([key, value]) =>
            value.toLowerCase().includes(query) || show(key, value).toLowerCase().includes(query),
        ),
      )
    : list
})
const rows = computed(() => items.value.slice((page.value - 1) * 15, page.value * 15))
const summaryKeys = Object.keys(measures) as (keyof typeof measures)[]
watch(current, () => {
  page.value = 1
  filter.value = ''
})
watch(filter, () => {
  page.value = 1
})
function trace(row: Record<string, string>) {
  return {
    path: '/trading',
    query: {
      source: 'simulation',
      day: props.statement.day,
      account: row.account,
      contract: row.contract || undefined,
      kind: current.value === 'positions' ? 'details' : row.orderId ? 'events' : 'orders',
      order: row.orderId || undefined,
      side:
        current.value === 'positions'
          ? row.side === '多'
            ? '买开'
            : row.side === '空'
              ? '卖开'
              : undefined
          : undefined,
    },
  }
}
</script>
<template>
  <section class="snapshot">
    <div class="bar cutoff">
      <span>统一样本序号 {{ statement.cutoff || '不可用' }}</span>
      <span>{{
        statement.asOf ? '样本截止 ' + show('asOf', statement.asOf) + ' 北京时间' : '样本截止不可用'
      }}</span>
      <span class="muted">合计金额 CNY · 缺失资料不计作零</span>
    </div>
    <div class="metrics">
      <div v-for="key in summaryKeys" :key="key">
        <span>{{ measures[key] }}</span>
        <b
          :class="{
            warn:
              ['pending', 'abnormal', 'issues', 'differences'].includes(key) && !!statement.summary[key],
          }"
          >{{ show(key, statement.summary[key]) }}</b
        >
      </div>
    </div>
    <nav class="bar" aria-label="试算单明细">
      <button v-if="previous" :aria-pressed="current === 'changes'" @click="current = 'changes'">
        批次差异 · {{ changes.length }}
      </button>
      <button
        v-for="(label, key) in tables"
        :key="key"
        :aria-pressed="current === key"
        @click="current = key"
      >
        {{ label }} · {{ statement[key].length }}
      </button>
      <span class="grow" />
      <input
        v-model="filter"
        type="search"
        class="entry"
        placeholder="筛选本表"
        aria-label="筛选试算明细"
      />
    </nav>
    <p class="explain muted" v-if="current === 'changes'">
      对比批次 #{{ previous?.batch.id }}。差额为当前试算减去对比批次。仅列出变化，缺失值无法计算差额。
    </p>
    <p v-else class="explain muted">{{ notes[current] }}</p>
    <div class="scroll">
      <table :aria-label="current === 'changes' ? '批次差异' : tables[current]">
        <thead>
          <tr>
            <th v-for="(label, key) in headers" :key="key" :class="{ numeric: amountKeys.has(key) }">
              {{ label }}
            </th>
            <th v-if="!['checks', 'changes'].includes(current)">核对</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="(row, index) in rows" :key="index">
            <td
              v-for="(_, key) in headers"
              :key="key"
              :class="{
                numeric: amountKeys.has(key),
                wrap: [
                  'detail',
                  'message',
                  'before',
                  'after',
                  'marginSource',
                  'feeSource',
                  'priceSource',
                ].includes(key),
                warn: key === 'status' && ['blocked', 'reversed', 'corrected'].includes(row.status),
                positive: key === 'status' && row.status === 'ok',
              }"
            >
              {{ show(key, row[key]) }}
            </td>
            <td v-if="!['checks', 'changes'].includes(current)">
              <template v-if="row.account">
                <RouterLink
                  v-if="current === 'books'"
                  class="link"
                  :to="{ path: '/reconcile', query: { account: row.account } }"
                  >资金对账</RouterLink
                >
                <RouterLink v-else class="link" :to="trace(row)">交易记录</RouterLink>
              </template>
              <span v-else>—</span>
            </td>
          </tr>
        </tbody>
      </table>
    </div>
    <p v-if="!rows.length" class="empty">
      {{
        filter
          ? '本表没有匹配项'
          : current === 'changes'
            ? '两份快照的核查内容和试算数值相同。'
            : '本批次无此类明细'
      }}
    </p>
    <div v-if="items.length > 15" class="pager">
      <span>共 {{ items.length }} 条</span>
      <el-pagination
        v-model:current-page="page"
        size="small"
        :pager-count="5"
        :page-size="15"
        :total="items.length"
        layout="prev,pager,next"
      />
    </div>
  </section>
</template>
<style scoped>
@import './trial.css';
.snapshot {
  min-width: 0;
}
.cutoff {
  font-size: 13px;
  margin: 10px 0;
  color: var(--text);
}
.metrics {
  display: grid;
  grid-template-columns: repeat(6, minmax(0, 1fr));
  gap: 12px;
  padding: 12px 14px;
  background: var(--soft);
  border-radius: 8px;
}
.metrics span {
  font-size: 12px;
  color: var(--muted);
}
.metrics b {
  display: block;
  font-size: 14px;
  font-weight: 600;
  color: var(--ink);
  font-variant-numeric: tabular-nums;
  overflow-wrap: anywhere;
  margin-top: 4px;
}
nav {
  margin-top: 10px;
  border-bottom: 1px solid var(--line);
  gap: 0 18px;
}
nav button {
  padding: 10px 0;
  border-bottom: 2px solid transparent;
  color: var(--text);
  font-size: 13px;
}
nav button:hover,
nav button[aria-pressed='true'] {
  color: var(--accent);
  border-color: var(--accent);
  font-weight: 600;
}
nav .entry {
  width: 150px;
  font-size: 13px;
}
.explain {
  font-size: 13px;
  padding: 10px 0;
  line-height: 1.6;
}
.scroll {
  max-height: 38vh;
}
.scroll th {
  position: sticky;
  top: 0;
  z-index: 1;
}
@media (max-width: 900px) {
  .metrics {
    grid-template-columns: repeat(4, minmax(0, 1fr));
  }
}
@media (max-width: 600px) {
  .metrics {
    grid-template-columns: repeat(2, minmax(0, 1fr));
    gap: 8px;
  }
  .bar {
    gap: 0 12px;
  }
  nav .entry {
    width: 100%;
    margin: 8px 0;
  }
}
</style>
