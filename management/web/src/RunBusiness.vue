<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { useRead } from './useRead'
import { timestamp } from './format'
import { Download, RefreshCw } from '@lucide/vue'

const props = defineProps<{ page: string }>()
type Row = (string | null)[]
type Result = {
  title: string
  note: string
  columns: string[]
  items: Row[]
  next: number
  cut: string
  run: string
  checkedAt: string
  frozen: boolean
}
const account = ref(''),
  term = ref('')
const history = ref<number[]>([])
const cut = ref('')
const after = computed(() => history.value.at(-1) ?? 0)
const url = computed(
  () =>
    '/api/run/business?' +
    new URLSearchParams({
      page: props.page,
      account: account.value,
      term: term.value,
      after: String(after.value),
      cut: cut.value,
    }),
)
const { data, error, refresh } = useRead<Result>(url)
function reload() {
  reset()
  refresh()
}
function reset() {
  history.value = []
  cut.value = ''
}
watch([account, term], reset, { flush: 'sync' })
function advance() {
  if (data.value?.next) {
    cut.value = data.value.cut
    history.value.push(data.value.next)
  }
}
const labels: Record<string, string> = {
  buy: '买',
  sell: '卖',
  matched: '相符',
  confirmed: '已确认',
  missing: '缺失',
  mismatch: '不一致',
  unknown: '未确认',
  conflict: '冲突',
}
function display(value: string | null) {
  return value === null ? '不可用' : (labels[value] ?? value)
}
function download() {
  const result = data.value
  if (!result) return
  const csv = [result.columns, ...result.items]
    .map((row) =>
      row
        .map((cell) => {
          const value = display(cell)
          const safe =
            /^[=+@\t\r\n-]/.test(value) && !/^-[0-9]+(?:\.[0-9]+)?$/.test(value) ? "'" + value : value
          return '"' + safe.replaceAll('"', '""') + '"'
        })
        .join(','),
    )
    .join('\r\n')
  const link = document.createElement('a')
  link.href = URL.createObjectURL(new Blob(['\ufeff', csv], { type: 'text/csv;charset=utf-8' }))
  link.download = [result.run, props.page, history.value.length + 1].join('-') + '.csv'
  link.click()
  setTimeout(() => URL.revokeObjectURL(link.href), 1000)
}
</script>
<template>
  <section class="panel evidence" aria-label="运行依据">
    <div class="tools">
      <el-input
        v-model.trim="account"
        placeholder="全部交易账户"
        aria-label="交易账户筛选"
        maxlength="32"
        clearable
      />
      <el-input
        v-model.trim="term"
        placeholder="全部交易段"
        aria-label="交易段筛选"
        maxlength="20"
        clearable
      />
      <el-button :icon="RefreshCw" @click="reload">刷新首屏</el-button>
      <el-button :icon="Download" :disabled="!data?.items.length" @click="download">导出本页</el-button>
    </div>
    <p v-if="error" role="alert">{{ error }}</p>
    <template v-else-if="data">
      <h2>{{ data.title }}</h2>
      <p class="muted">
        批次 {{ data.run }} · 核账 {{ timestamp(data.checkedAt) }} · 金额为币种最小单位
      </p>
      <p>{{ data.note }}</p>
      <p v-if="data.frozen" class="negative" role="alert">本批次存在未决，保留冻结。</p>
      <div class="scroll">
        <table>
          <thead>
            <tr>
              <th v-for="col in data.columns" :key="col">{{ col }}</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="(row, i) in data.items" :key="i">
              <td v-for="(cell, j) in row" :key="j">
                <RouterLink
                  v-if="cell && data.columns[j] === '交易账户'"
                  :to="{ name: 'accounts', query: { q: cell } }"
                  >{{ cell }}</RouterLink
                >
                <template v-else>{{ display(cell) }}</template>
              </td>
            </tr>
          </tbody>
        </table>
      </div>
      <p v-if="!data.items.length">当前筛选条件下无核账记录</p>
      <div class="tools">
        <el-button :disabled="!history.length" @click="history.pop()">上一页</el-button>
        <span>第 {{ history.length + 1 }} 页</span
        ><el-button :disabled="!data.next" @click="advance">下一页</el-button>
      </div>
    </template>
    <p v-else role="status">正在读取独立核账结果…</p>
  </section>
</template>
<style scoped>
.evidence {
  padding: 20px;
  min-width: 0;
}
.tools {
  display: flex;
  align-items: center;
  gap: 10px;
  flex-wrap: wrap;
}
.tools .el-input {
  width: min(190px, 100%);
}
.tools .el-button {
  margin: 0;
}
h2 {
  margin-top: 20px;
  font-size: 17px;
}
p {
  margin: 8px 0;
  line-height: 1.6;
}
.scroll {
  overflow: auto;
  margin: 16px 0;
}
table {
  border-collapse: collapse;
  width: 100%;
  white-space: nowrap;
  font-variant-numeric: tabular-nums;
}
th,
td {
  text-align: right;
  padding: 11px 14px;
  border-bottom: 1px solid #e4eaf3;
}
th {
  background: #f4f7fc;
  color: #445776;
}
a {
  color: #225be0;
}
</style>
