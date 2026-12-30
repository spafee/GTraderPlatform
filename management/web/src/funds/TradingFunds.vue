<script setup lang="ts">
import { downloadFile } from '../shared/download'
import { errorText } from '../api'
import { ElMessage } from 'element-plus'
import { computed, ref, watch } from 'vue'
import { useRoute } from 'vue-router'
import { RefreshCw, Download } from '@lucide/vue'
import { useSession } from '../session'
import { useRead } from '../useRead'
import { amount } from './model'

type Page = 'funds' | 'ledger' | 'reconcile'
type Fields = Record<string, string | null>
type Reply = { next: number; cut: string; frozen: boolean } & (
  { columns: string[]; items: (string | null)[][] } | { items: { record: Fields; comparison: string }[] }
)
const props = defineProps<{ page: Page }>()
const session = useSession()
const route = useRoute()
const account = ref(''),
  term = ref('')
const history = ref<number[]>([])
const cut = ref('')
const titles = { funds: '交易账户余额', ledger: '逐单费用与占用', reconcile: '逐户资金差额' }
const endpoints = {
  funds: '/api/run/records?kind=funds',
  ledger: '/api/run/business?page=ledger',
  reconcile: '/api/run/records?kind=capital',
}
const metrics = {
  funds: {
    balance: '余额',
    available: '交易可用',
    used_margin: '已用保证金',
    frozen_margin: '冻结保证金',
    frozen_fees: '冻结手续费',
    fee: '手续费',
    opening: '期初余额',
    filled: '成交手数',
    working: '在途手数',
  },
  ledger: {
    notional: '名义金额',
    fee: '手续费',
    used_margin: '已用保证金',
    frozen_margin: '冻结保证金',
    frozen_fees: '冻结手续费',
  },
  reconcile: {
    fee_delta: '手续费差额',
    margin_delta: '保证金差额',
    available_delta: '可用差额',
    oms_lots: '委托成交量',
    effective_lots: '有效成交量',
    fee: '账面手续费',
    order_fee: '逐单手续费合计',
    used_margin: '账面保证金',
    order_margin: '逐单保证金合计',
  },
}
const states: Record<string, string> = {
  matched: '相符',
  missing: '资料缺失',
  mismatch: '不一致',
  unknown: '未确认',
  duplicate: '重复',
}
function reset() {
  history.value = []
  cut.value = ''
}
watch([account, term], reset, { flush: 'sync' })
// Trading IDs must never populate a management account picker or application.
watch(
  [() => route.query.q, () => route.query.term],
  ([id, segment]) => {
    account.value = typeof id === 'string' ? id : ''
    term.value = typeof segment === 'string' ? segment : ''
  },
  { immediate: true },
)
const url = computed(() => {
  if (
    session.user?.dataProfile !== 'runtime' ||
    !session.user.businessDay ||
    !(session.admin || (session.user.role === 'viewer' && props.page === 'funds'))
  )
    return ''
  return (
    endpoints[props.page] +
    '&' +
    new URLSearchParams({
      account: account.value,
      term: term.value,
      after: String(history.value.at(-1) ?? 0),
      cut: cut.value,
      basis: 'business',
    })
  )
})
const { data, error, refresh } = useRead<Reply>(url)
function reload() {
  reset()
  refresh()
}
function next() {
  if (!data.value?.next) return
  cut.value = data.value.cut
  history.value.push(data.value.next)
}
const rows = computed<Fields[]>(() => {
  const result = data.value
  if (!result) return []
  if (!('columns' in result))
    return result.items.map(({ record, comparison }) => ({ ...record, comparison }))
  // The ledger endpoint names its columns. Bind by name so reordering cannot swap amounts.
  const fields = {
    account: '交易账户',
    day: '交易日',
    term: '交易段',
    cut: '截止',
    order: '委托号',
    ...metrics.ledger,
  }
  return result.items.map((row) =>
    Object.fromEntries(
      Object.entries(fields).map(([key, name]) => [key, row[result.columns.indexOf(name)] ?? null]),
    ),
  )
})
function day(value: string | null) {
  return value?.replace(/^(\d{4})(\d{2})(\d{2})$/, '$1-$2-$3') || '不可用'
}
function status(row: Fields) {
  return states[row.comparison ?? ''] ?? '不可用'
}
function trace(row: Fields, path: string) {
  return { path, query: { q: row.account, term: row.term } }
}
async function download() {
  const result = data.value
  if (!result || result.frozen) return
  const params = new URLSearchParams({
    page: props.page,
    account: account.value,
    term: term.value,
    after: String(history.value.at(-1) ?? 0),
    cut: result.cut,
  })
  try {
    await downloadFile(
      '/api/run/business/export?' + params,
      props.page + '-' + (history.value.length + 1) + '.csv',
    )
  } catch (e) {
    ElMessage.error(errorText(e))
  }
}
</script>
<template>
  <div v-if="url" class="trading-funds" role="group" :aria-label="titles[page]">
    <div class="phead">
      <h2>{{ titles[page] }}</h2>
      <div class="toolbar">
        <el-input
          v-model.trim="account"
          aria-label="交易账户筛选"
          placeholder="全部交易账户"
          maxlength="32"
          clearable
        />
        <el-input
          v-model.trim="term"
          aria-label="交易段筛选"
          placeholder="全部交易段"
          maxlength="20"
          clearable
        />
        <button type="button" class="icon" :aria-label="'刷新' + titles[page]" @click="reload">
          <RefreshCw :size="16" />
        </button>
        <el-button
          v-if="page !== 'funds' && session.can('funds.export')"
          :disabled="!rows.length || data?.frozen"
          :icon="Download"
          @click="download"
          >导出本页</el-button
        >
      </div>
    </div>
    <p v-if="error" role="alert" class="loading negative">
      {{ error }} <button class="link" @click="reload">重试</button>
    </p>
    <p v-else-if="!data" role="status" class="loading">正在查询…</p>
    <template v-else>
      <p v-if="data.frozen" class="loading negative" role="alert">本批次存在未决，保留冻结。</p>
      <div class="scroll">
        <table :aria-label="titles[page]">
          <thead>
            <tr>
              <th>交易日</th>
              <th>交易账户</th>
              <th>交易段</th>
              <th>截止</th>
              <th v-if="page === 'ledger'">委托号</th>
              <th v-if="page === 'reconcile'">核对结果</th>
              <th class="numeric" v-for="(label, key) in metrics[page]" :key="key">{{ label }}</th>
              <th v-if="session.admin">查看</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="(row, index) in rows" :key="index">
              <td>{{ day(row.day) }}</td>
              <td class="code">{{ row.account || '不可用' }}</td>
              <td>{{ row.term || '不可用' }}</td>
              <td>{{ row.cut || '不可用' }}</td>
              <td v-if="page === 'ledger'">{{ row.order || '不可用' }}</td>
              <td
                v-if="page === 'reconcile'"
                :class="row.comparison === 'matched' ? 'positive' : 'negative'"
              >
                {{ status(row) }}
              </td>
              <td class="numeric" v-for="(_, key) in metrics[page]" :key="key">
                {{ amount(row[key], key.endsWith('_delta')) }}
              </td>
              <td v-if="session.admin">
                <template v-if="row.account && row.term">
                  <RouterLink class="link" v-if="page !== 'funds'" :to="trace(row, '/funds')"
                    >余额</RouterLink
                  >
                  <RouterLink class="link" v-if="page !== 'ledger'" :to="trace(row, '/ledger')"
                    >逐单费用</RouterLink
                  >
                  <RouterLink class="link" v-if="page !== 'reconcile'" :to="trace(row, '/reconcile')"
                    >差额</RouterLink
                  >
                </template>
              </td>
            </tr>
          </tbody>
        </table>
      </div>
      <p v-if="!rows.length" role="status" class="loading">暂无匹配的{{ titles[page] }}</p>
      <div class="pager">
        <span
          >金额按币种最小单位列示。{{
            page === 'ledger'
              ? '逐单费用与保证金不计入出入金汇总。'
              : page === 'reconcile'
                ? '按交易段核对委托、成交和费用。'
                : '各交易段单独列示。'
          }}</span
        >
        <div class="toolbar" v-if="history.length || data.next">
          <el-button size="small" :disabled="!history.length" @click="history.pop()">上一页</el-button>
          <span>第 {{ history.length + 1 }} 页</span>
          <el-button size="small" :disabled="!data.next" @click="next">下一页</el-button>
        </div>
      </div>
    </template>
  </div>
</template>
<style scoped>
@import '../operations/table.css';
.trading-funds {
  border-bottom: 1px solid var(--line);
}
.phead {
  padding-block: 10px;
}
.el-input {
  width: min(148px, 100%);
}
.scroll {
  max-height: 360px;
}
.scroll th {
  position: sticky;
  top: 0;
  z-index: 1;
}
.link + .link {
  margin-left: 12px;
}
</style>
