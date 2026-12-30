<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import { RefreshCw, FilePlus2 } from '@lucide/vue'
import TradingFunds from '../funds/TradingFunds.vue'
import { useRead } from '../useRead'
import { useSession } from '../session'
import { money, timestamp } from '../format'
import AccountPicker from '../shared/AccountPicker.vue'
import { states, type Book, type Status } from './model'
import FxTable from './FxTable.vue'
import StatementEditor from './StatementEditor.vue'
import StatementHistory from './StatementHistory.vue'
import './reconcile.css'

defineProps<{ page: string; admin: boolean }>()
const route = useRoute(),
  router = useRouter(),
  session = useSession()
const focus = computed(() => (typeof route.query.id === 'string' ? route.query.id : ''))
function resetFocus() {
  if (focus.value) void router.replace({ query: { ...route.query, id: undefined } })
}
const account = computed({
  get: () => (typeof route.query.account === 'string' ? route.query.account : ''),
  set: (id: string) => {
    void router.replace({ query: { ...route.query, account: id || undefined, id: undefined } })
  },
})
const state = shallowRef(''),
  day = shallowRef(''),
  current = shallowRef(1)
const editing = shallowRef<Book>(),
  viewing = shallowRef('')
const {
  data: book,
  error: bookError,
  refresh: readBook,
} = useRead<Book>(
  computed(() =>
    account.value ? '/api/reconcile/context?account=' + encodeURIComponent(account.value) : '',
  ),
)
const { data, error, refresh } = useRead<{ items: Status[]; total: number }>(
  computed(
    () =>
      '/api/reconcile?' +
      new URLSearchParams({
        ...(focus.value ? { id: focus.value } : {}),
        account: account.value,
        state: state.value,
        day: day.value,
        page: String(current.value),
        size: '20',
      }),
  ),
)
watch([account, state, day, focus], () => {
  current.value = 1
  editing.value = undefined
  viewing.value = ''
})
function reload() {
  readBook()
  refresh()
}
function editorClosed(id?: string) {
  editing.value = undefined
  if (id) {
    resetFocus()
    state.value = ''
    day.value = ''
    current.value = 1
  }
  reload()
}
function detailClosed() {
  viewing.value = ''
  refresh()
}
</script>
<template>
  <div class="recon stack">
    <section class="panel">
      <TradingFunds page="reconcile" />
      <div class="bar phead">
        <h2>账户与截止</h2>
        <AccountPicker v-model="account" label="选择对账账户" class="picker" />
        <el-button :icon="RefreshCw" aria-label="刷新资金对账" @click="reload" />
        <span class="grow" />
        <el-button
          v-if="session.can('funds.write')"
          :disabled="!book || !!book.unavailable"
          type="primary"
          :icon="FilePlus2"
          @click="editing = book"
          >录入对账单</el-button
        >
      </div>
      <p v-if="bookError" class="hint negative" role="alert">{{ bookError }}</p>
      <p v-else-if="!account" class="hint">
        请选择账户查看各币种账面与结算汇率。下方展示权限范围内的对账历史。
      </p>
      <p v-else-if="!book" class="hint" role="status">正在读取账户账面…</p>
      <template v-else>
        <div class="key info">
          <span>{{ book.name }} · {{ book.group }}</span>
          <span
            >交易日<strong>{{ book.day }}</strong></span
          >
          <span
            >账面截止<strong>{{ book.cutoff || '不可用' }}</strong></span
          >
          <span v-if="book.counter"
            >模拟柜台<strong>{{ book.counter }} / {{ book.external }}</strong></span
          >
        </div>
        <p v-if="book.unavailable" class="warn hint">{{ book.unavailable }}，暂不可录入对账单。</p>
        <div class="key info totals">
          <span
            >折合权益 CNY<strong>{{ money(book.totalEquity) }}</strong></span
          >
          <span
            >外币重估损益 CNY<strong>{{ money(book.totalFx, true) }}</strong></span
          >
        </div>
        <FxTable :book="book" />
      </template>
    </section>
    <section class="panel">
      <div class="bar phead">
        <h2>对账历史</h2>
        <template v-if="focus"
          ><span>申请 #{{ focus }}</span
          ><button type="button" class="link" @click="resetFocus">清除定位</button></template
        >
        <input type="date" v-model="day" aria-label="筛选交易日" class="filter" />
        <select v-model="state" aria-label="对账进度" class="filter">
          <option value="">全部进度</option>
          <option v-for="(v, k) in states" :key="k" :value="k">{{ v }}</option>
        </select>
        <span class="grow" />
        <small class="muted">按同一截止核对，仅保存快照与处理记录</small>
      </div>
      <div class="scroll">
        <table aria-label="资金对账历史">
          <thead>
            <tr>
              <th>编号</th>
              <th>交易日</th>
              <th>账户</th>
              <th>柜台 / 外部账号</th>
              <th>账面截止（北京）</th>
              <th>异常币种</th>
              <th>进度</th>
              <th>录入人</th>
              <th>操作</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="r in data?.items" :key="r.id">
              <td>#{{ r.id }}</td>
              <td>{{ r.day }}</td>
              <td>{{ r.account }}</td>
              <td>{{ r.counter }} / {{ r.external }}</td>
              <td>{{ timestamp(r.cutoff) }}</td>
              <td :class="{ negative: r.issues > 0 }">{{ r.issues }}</td>
              <td :class="r.state === 'verified' ? 'positive' : 'warn'">{{ states[r.state] }}</td>
              <td>{{ r.creator }}</td>
              <td><button class="link" @click="viewing = r.id">查看详情</button></td>
            </tr>
          </tbody>
        </table>
      </div>
      <p v-if="error" role="alert" class="loading">
        {{ error }} <button class="link" @click="refresh">重试</button>
      </p>
      <p v-else-if="!data?.items.length" class="loading" role="status">
        {{ data ? '没有匹配的对账记录' : '正在读取对账记录…' }}
      </p>
      <div class="pager">
        <span>共 {{ data?.total ?? '—' }} 条</span
        ><el-pagination
          v-if="data && data.total > 20"
          v-model:current-page="current"
          size="small"
          :page-size="20"
          :total="data.total"
          layout="prev,pager,next"
        />
      </div>
    </section>
  </div>
  <StatementEditor v-if="editing" :book="editing" @close="editorClosed" />
  <StatementHistory v-if="viewing" :id="viewing" @close="detailClosed" />
</template>
<style scoped>
.picker {
  width: min(100%, 286px);
}
.info {
  background: var(--soft);
  padding: 11px var(--pad);
}
.totals {
  background: var(--paper);
}
.totals strong {
  font-size: 16px;
}
.phead {
  justify-content: flex-start;
}
:is(th, td):last-child {
  position: sticky;
  right: 0;
  border-left: 1px solid var(--line);
  background: var(--paper);
}
th:last-child {
  background: var(--soft);
}
</style>
