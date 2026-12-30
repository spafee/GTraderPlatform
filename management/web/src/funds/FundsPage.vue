<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import { ElMessage } from 'element-plus'
import { Plus, RefreshCw } from '@lucide/vue'
import TradingFunds from './TradingFunds.vue'
import { useRead } from '../useRead'
import { useSession } from '../session'
import { timestamp } from '../format'
import { statusLabel } from '../types'
import AccountPicker from '../shared/AccountPicker.vue'
import ApplicationDialog from './ApplicationDialog.vue'
import ReviewDialog from './ReviewDialog.vue'
import BalancePanel from './BalancePanel.vue'
import { kinds, states, amount, blocked, type FundRequest, type Page, type Balances } from './model'

defineOptions({ inheritAttrs: false })
const session = useSession()
const route = useRoute()
const router = useRouter()
const focus = computed(() => (typeof route.query.id === 'string' ? route.query.id : ''))
function resetFocus() {
  if (focus.value) void router.replace({ query: { ...route.query, id: undefined } })
}
const account = computed({
  get: () => (typeof route.query.account === 'string' ? route.query.account : ''),
  set: (id: string) => {
    void router.replace({
      path: '/funds',
      query: {
        q: route.query.q,
        term: route.query.term,
        account: id || undefined,
        currency: route.query.currency,
      },
    })
  },
})
const currency = shallowRef('')
watch(
  () => route.query.currency,
  (q) => {
    currency.value = typeof q === 'string' ? q.toUpperCase() : ''
  },
  { immediate: true },
)
const state = shallowRef('')
const kind = shallowRef('')
const page = shallowRef(1)
const balancePage = shallowRef(1)
const detail = shallowRef<FundRequest>()
const applying = shallowRef(false)
const original = shallowRef<FundRequest>()
const balancesOnly = computed(
  () => session.user?.dataProfile === 'runtime' && session.user.role === 'viewer',
)
const writable = computed(() => session.can('funds.write'))
const valid = computed(
  () =>
    (!currency.value || /^[A-Z]{3}$/.test(currency.value)) &&
    (!account.value || /^\d{6,18}$/.test(account.value)),
)
watch(
  [account, currency, focus],
  () => {
    balancePage.value = 1
    detail.value = undefined
    original.value = undefined
    applying.value = false
  },
  { flush: 'sync' },
)
watch([account, currency, state, kind, focus], () => (page.value = 1), { flush: 'sync' })
const balance = useRead<Balances>(
  computed(() =>
    balancesOnly.value || !valid.value || !account.value
      ? ''
      : '/api/funds/balances?' +
        new URLSearchParams({
          account: account.value,
          currency: currency.value,
          page: String(balancePage.value),
          size: '10',
        }),
  ),
)
const { data, error, refresh } = useRead<Page<FundRequest>>(
  computed(() =>
    balancesOnly.value || !valid.value
      ? ''
      : '/api/funds/requests?' +
        new URLSearchParams({
          ...(focus.value ? { id: focus.value } : {}),
          account: account.value,
          currency: currency.value,
          state: state.value,
          kind: kind.value,
          page: String(page.value),
          size: '20',
        }),
  ),
)
const info = computed(() => balance.data.value)
function reload() {
  refresh()
  balance.refresh()
}
function close(shouldRefresh: boolean) {
  detail.value = undefined
  applying.value = false
  original.value = undefined
  if (shouldRefresh) reload()
}
function saved(row: FundRequest) {
  if (applying.value || original.value) {
    resetFocus()
    kind.value = ''
    state.value = ''
    page.value = 1
    if (currency.value && currency.value !== row.currency && currency.value !== row.peerCurrency)
      currency.value = ''
  }
  close(true)
  ElMessage.success('申请 #' + row.id + ' · ' + states[row.state])
}
</script>

<template>
  <div class="stack funds">
    <section class="panel">
      <TradingFunds page="funds" />
      <template v-if="!balancesOnly">
        <div class="toolbar controls">
          <AccountPicker v-model="account" label="选择资金账户" />
          <el-input
            :model-value="currency"
            @update:model-value="(v: string) => (currency = v.trim().toUpperCase())"
            id="fund-filter-currency"
            aria-label="资金币种"
            maxlength="3"
            placeholder="全部币种"
            clearable
          />
          <button type="button" class="icon" aria-label="刷新资金" @click="reload">
            <RefreshCw :size="16" />
          </button>
          <span class="grow" />
          <RouterLink
            v-if="account && valid && session.can('mandates.read')"
            class="link"
            :to="{ path: '/mandates', query: { account } }"
            >交易权限</RouterLink
          >
          <el-button
            v-if="writable"
            type="primary"
            :icon="Plus"
            :disabled="!info || blocked(info.status)"
            @click="applying = true"
            >发起资金申请</el-button
          >
        </div>
        <p v-if="!valid" role="alert" class="note negative">请核对账户编号和三位币种代码。</p>
        <p v-else-if="!account" class="note muted">
          请选择账户查看各币种余额、入金与出金权限。下方显示可见范围内的资金申请。
        </p>
        <p v-else-if="balance.error.value" role="alert" class="note negative">
          {{ balance.error.value }} <button class="link" @click="balance.refresh">重试</button>
        </p>
        <p v-else-if="!info" class="note muted">正在读取账户余额…</p>
        <template v-else>
          <div class="toolbar summary">
            <strong>{{ account }} · {{ statusLabel(info.status) }}</strong>
            <span class="muted">交易日 {{ info.day }}</span>
            <span :class="info.deposit ? 'positive' : 'muted'">{{
              info.deposit ? '可入金' : '不可入金'
            }}</span>
            <span :class="info.withdraw ? 'positive' : 'muted'">{{
              info.withdraw ? '可出金' : '不可出金'
            }}</span>
            <span v-if="blocked(info.status)" class="warn">当前状态不允许发起申请</span>
          </div>
          <BalancePanel :data="info" v-model:page="balancePage" />
        </template>
      </template>
    </section>
    <section v-if="!balancesOnly" class="panel">
      <div class="phead">
        <h2>资金申请与复核</h2>
        <div class="toolbar">
          <template v-if="focus"
            ><span>申请 #{{ focus }}</span
            ><button type="button" class="link" @click="resetFocus">清除定位</button></template
          >
          <select v-model="kind" aria-label="业务筛选">
            <option value="">全部业务</option>
            <option v-for="(label, key) in kinds" :key="key" :value="key">{{ label }}</option>
          </select>
          <select v-model="state" aria-label="复核状态">
            <option value="">全部状态</option>
            <option v-for="(label, key) in states" :key="key" :value="key">{{ label }}</option>
          </select>
        </div>
      </div>
      <div class="scroll">
        <table aria-label="资金申请">
          <thead>
            <tr>
              <th>申请编号</th>
              <th>业务</th>
              <th>账户</th>
              <th class="numeric">申请金额</th>
              <th>对手账户</th>
              <th>状态</th>
              <th>申请人</th>
              <th>申请时间（北京）</th>
              <th class="numeric">操作</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="row in data?.items" :key="row.id">
              <td>
                <button class="link" @click="detail = row">#{{ row.id }}</button>
              </td>
              <td>
                {{ kinds[row.kind] }}
                <span v-if="row.originalId" class="muted">原 #{{ row.originalId }}</span>
              </td>
              <td>{{ row.account }}</td>
              <td class="numeric">{{ amount(row.amount) }} {{ row.currency }}</td>
              <td>{{ row.peer || '—' }}</td>
              <td
                :class="{
                  warn: row.state === 'pending',
                  positive: row.state === 'approved',
                  negative: row.state === 'rejected',
                }"
              >
                {{ states[row.state] }}
              </td>
              <td>{{ row.applicant }}</td>
              <td class="muted">{{ timestamp(row.submittedAt) }}</td>
              <td class="numeric">
                <button class="link" @click="detail = row">
                  {{
                    row.state === 'pending' &&
                    session.can('review') &&
                    row.applicant !== session.user?.username
                      ? '复核'
                      : '详情'
                  }}
                </button>
                <button
                  v-if="
                    writable && row.canReverse && row.kind !== 'reversal' && row.state === 'approved'
                  "
                  class="link"
                  @click="original = row"
                >
                  冲正
                </button>
                <RouterLink class="link" :to="{ path: '/ledger', query: { request: row.id } }"
                  >流水</RouterLink
                >
              </td>
            </tr>
          </tbody>
        </table>
      </div>
      <p v-if="error" role="alert" class="loading">
        {{ error }} <button class="link" @click="refresh">重试</button>
      </p>
      <p v-else-if="!data || !data.total" role="status" class="loading">
        {{ !valid ? '请补全筛选条件' : data ? '暂无匹配的资金申请' : '正在查询…' }}
      </p>
      <div v-if="data" class="pager">
        <span>共 {{ data.total }} 条 · 仅离线模拟，申请与复核由不同人员办理</span>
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
    </section>
  </div>
  <ApplicationDialog
    v-if="writable && (applying || original)"
    :original="original"
    :account="account"
    :currency="currency"
    :info="info"
    @close="close"
    @saved="saved"
  />
  <ReviewDialog v-if="detail" :item="detail" @close="close" @saved="saved" />
</template>

<style scoped>
@import '../operations/table.css';
.controls {
  padding: 16px var(--pad);
}
.controls :deep(.el-select) {
  width: 255px;
}
.controls .el-input {
  width: 122px;
}
.summary,
.note {
  padding: 0 var(--pad) 15px;
  font-size: 13px;
}
.summary {
  gap: 8px 16px;
}
.phead {
  padding: 12px var(--pad);
}
select {
  font: inherit;
  background: var(--paper);
  border: 1px solid var(--line);
  border-radius: 7px;
  padding: 5px 8px;
}
.link + .link {
  margin-left: 12px;
}
@media (max-width: 580px) {
  .controls :deep(.el-select) {
    width: 100%;
  }
  .controls .el-input {
    flex: 1;
    min-width: 103px;
  }
  .controls .grow {
    display: none;
  }
}
</style>
