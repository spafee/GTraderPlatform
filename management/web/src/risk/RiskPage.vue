<script setup lang="ts">
import BusinessRows from '../BusinessRows.vue'
import { computed, shallowRef, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import { RefreshCw, ShieldAlert } from '@lucide/vue'
import { useSession } from '../session'
import { useRead } from '../useRead'
import { useLiveRefresh } from '../live'
import { timestamp } from '../format'
import AccountPicker from '../shared/AccountPicker.vue'
import MainPicker from '../accounts/AccountPicker.vue'
import {
  sources,
  scopes,
  categories,
  category,
  states,
  actions,
  observed,
  summarize,
  type Metric,
  type Monitor,
  type RiskCase,
  type Scope,
  type Snapshot,
} from './model'
import FamilyMonitor from './FamilyMonitor.vue'
import RiskActionDialog from './RiskActionDialog.vue'
import EvidenceTable from './EvidenceTable.vue'
import './risk.css'

defineProps<{ admin: boolean; page: string }>()
const session = useSession(),
  route = useRoute()
const router = useRouter()
const focus = computed(() => (typeof route.query.id === 'string' ? route.query.id : ''))
function resetFocus() {
  if (focus.value) void router.replace({ query: { ...route.query, id: undefined } })
}
const sourceOptions =
  session.user?.dataProfile === 'runtime' ? { ...sources, simulation: '内部账户账簿' } : sources
const source = shallowRef<Scope['source']>('simulation')
const scope = shallowRef<Scope['scope']>('account')
const target = shallowRef('')
const currency = shallowRef('CNY')
const day = shallowRef(session.user?.businessDay ?? '')
const mode = shallowRef<'metrics' | 'cases'>('metrics')
const filter = shallowRef<keyof typeof categories>('all')
const caseState = shallowRef('')
const current = shallowRef(1)
const monitor = shallowRef<Snapshot>()
const dialog = shallowRef<{ current: Snapshot; metric?: Metric; item?: RiskCase }>()
const writable = computed(() => session.can('risk.write'))
const { data: directory, error: directoryError } = useRead<{ groups: { name: string }[] }>(
  computed(() => (scope.value === 'group' ? '/api/account-directory' : '')),
)
const { data: first } = useRead<{ items: { id: string }[] }>(
  computed(() => (!route.query.account ? '/api/accounts?size=1&sort=id&dir=asc&days=0' : '')),
)
let initialized = false
watch(first, (v) => {
  if (!initialized && !target.value && scope.value === 'account' && v?.items[0]) {
    target.value = v.items[0].id
    initialized = true
  }
})
watch(
  () => route.query.account,
  (id) => {
    if (typeof id === 'string') {
      scope.value = 'account'
      target.value = id
      initialized = true
    }
  },
  { immediate: true },
)
watch(
  () => route.query,
  (q) => {
    if (focus.value) mode.value = 'cases'
    if (
      typeof q.id !== 'string' ||
      typeof q.target !== 'string' ||
      typeof q.currency !== 'string' ||
      typeof q.day !== 'string'
    )
      return
    if (
      (q.scope !== 'account' && q.scope !== 'group' && q.scope !== 'family') ||
      (q.source !== 'simulation' && q.source !== 'platform')
    )
      return
    initialized = true
    scope.value = q.scope
    source.value = q.source
    target.value = q.target
    currency.value = q.currency
    day.value = q.day
    caseState.value = ''
  },
  { immediate: true },
)
const url = computed(() =>
  target.value && /^[A-Z]{3}$/.test(currency.value)
    ? '/api/risk/watch?' +
      new URLSearchParams({
        ...(focus.value ? { id: focus.value } : {}),
        source: source.value,
        scope: scope.value,
        target: target.value,
        currency: currency.value,
        day: day.value,
        size: '10',
        page: String(current.value),
        state: caseState.value,
      })
    : '',
)
const { data, error, refresh } = useRead<Monitor>(url, true)
const snap = computed(() => data.value?.snapshot)
const { connected } = useLiveRefresh(() => {
  if (!dialog.value && url.value) refresh()
})
const rows = computed(
  () =>
    snap.value?.metrics.filter((m) => filter.value === 'all' || category(m.key) === filter.value) ?? [],
)
const raised = computed(() => snap.value?.metrics.filter((m) => m.breach === true).length ?? 0)
const compared = computed(() => snap.value?.metrics.filter((m) => m.breach !== null).length ?? 0)
watch([scope, source, target, currency, day, caseState, focus], () => {
  current.value = 1
  dialog.value = undefined
})
function switchScope() {
  target.value = ''
  initialized = true
}
function inspect(metric?: Metric, item?: RiskCase) {
  if (snap.value) dialog.value = { current: snap.value, metric, item }
}
function close(saved: boolean) {
  if (saved && !dialog.value?.item) resetFocus()
  dialog.value = undefined
  if (saved) {
    current.value = 1
    caseState.value = ''
    mode.value = 'cases'
  }
  refresh()
}
function canReview(item: RiskCase) {
  return (
    item.state === 'pending' &&
    item.proposer !== session.user?.username &&
    session.can('review') &&
    (item.kind !== 'liquidate' || session.can('risk.liquidate'))
  )
}
function changeCurrency(e: Event) {
  currency.value = (e.target as HTMLInputElement).value.trim().toUpperCase()
}
function changeDay(e: Event) {
  day.value = (e.target as HTMLInputElement).value
}
</script>
<template>
  <div class="risk-panel stack">
    <section class="panel">
      <div class="phead strip">
        <select class="field" v-model="source" aria-label="风险数据来源">
          <option v-for="(v, k) in sourceOptions" :key="k" :value="k">{{ v }}</option>
        </select>
        <select v-model="scope" aria-label="风险范围" class="field" @change="switchScope">
          <option v-for="(v, k) in scopes" :key="k" :value="k">{{ v }}</option>
        </select>
        <AccountPicker v-if="scope === 'account'" v-model="target" label="选择风险账户" class="picker" />
        <MainPicker
          v-else-if="scope === 'family'"
          id="risk-parent"
          v-model="target"
          level="主账户"
          class="picker"
          placeholder="选择主账户"
        />
        <select v-else v-model="target" aria-label="选择风险账户组" class="field picker">
          <option value="" disabled>选择账户组</option>
          <option v-for="g in directory?.groups" :key="g.name" :value="g.name">{{ g.name }}</option>
        </select>
        <input
          type="date"
          aria-label="风险交易日"
          :value="day || snap?.day"
          class="field"
          @change="changeDay"
        />
        <input
          :value="currency"
          class="field currency"
          aria-label="观察币种"
          maxlength="3"
          @input="changeCurrency"
        />
        <el-button :icon="RefreshCw" aria-label="刷新风险观察" @click="refresh" />
        <span class="grow" />
        <el-button
          v-if="
            session.admin &&
            session.user?.allAccounts &&
            session.can('mandates.read') &&
            session.can('rates.read') &&
            snap?.scope === 'family' &&
            snap.source === 'simulation' &&
            snap.day === data?.tradeDay
          "
          @click="monitor = snap"
          >主子风险监控</el-button
        >
        <el-button
          v-if="writable"
          type="primary"
          :icon="ShieldAlert"
          :disabled="!snap"
          @click="inspect()"
          >处置申请</el-button
        >
      </div>
      <p v-if="scope === 'group' && directoryError" class="footnote negative" role="alert">
        {{ directoryError }}
      </p>
      <p v-else-if="!target" class="footnote">请选择观察对象。主子及账户组共享额度须具备完整组授权。</p>
      <p v-else-if="!url" class="footnote">币种须为三个大写字母。</p>
      <p v-else-if="error" class="footnote negative" role="alert">
        {{ error }} <button class="link" @click="refresh">重试</button>
      </p>
      <p v-else-if="!snap" class="footnote" role="status">正在读取观察依据…</p>
      <template v-else>
        <div class="basis">
          <EvidenceTable :snapshot="snap" />
          <span class="badge" :class="{ offline: !connected }">{{
            connected ? '刷新通知已连接' : '手动刷新'
          }}</span>
        </div>
      </template>
    </section>
    <section class="panel">
      <div class="phead strip">
        <div class="tabs">
          <button :aria-pressed="mode === 'metrics'" @click="mode = 'metrics'">风险指标</button>
          <button :aria-pressed="mode === 'cases'" @click="mode = 'cases'">申请与复核</button>
        </div>
        <template v-if="mode === 'cases' && focus"
          ><span>申请 #{{ focus }}</span
          ><button type="button" class="link" @click="resetFocus">清除定位</button></template
        >
        <span v-if="mode === 'metrics' && snap" class="muted"
          >已比较 {{ compared }} 项 ·
          <strong :class="{ negative: raised }">{{ raised }} 项越限</strong></span
        >
        <span class="grow" />
        <select v-if="mode === 'metrics'" v-model="filter" class="field" aria-label="风险指标分类">
          <option v-for="(v, k) in categories" :key="k" :value="k">{{ v }}</option>
        </select>
        <select v-else v-model="caseState" class="field" aria-label="风险申请进度">
          <option value="">全部进度</option>
          <option v-for="(v, k) in states" :key="k" :value="k">{{ v }}</option>
        </select>
      </div>
      <div class="scroll" v-if="mode === 'metrics'">
        <table aria-label="风险观察指标">
          <thead>
            <tr>
              <th>观察指标</th>
              <th class="right">观察值</th>
              <th class="right">管理限额</th>
              <th>比较结果</th>
              <th>口径或缺失依据</th>
              <th v-if="writable" class="last">操作</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="m in rows" :key="m.key">
              <td class="strong">{{ m.label }}</td>
              <td class="num right" :class="{ negative: m.breach }">{{ observed(m) }}</td>
              <td class="num right">
                {{ m.limit ? (m.min ? '≥ ' : '≤ ') + m.limit : '—' }}
                <small v-if="m.version" class="muted">v{{ m.version }}</small>
              </td>
              <td>
                <span v-if="!m.value" class="muted">不可用</span>
                <span v-else-if="m.breach === null" class="muted">{{
                  m.key === 'pnl' ? '仅展示' : '未设限'
                }}</span>
                <span v-else :class="m.breach ? 'negative' : 'positive'">{{
                  m.breach ? '越限' : '未越限'
                }}</span>
              </td>
              <td class="muted">{{ m.missing || m.description }}</td>
              <td v-if="writable" class="last">
                <button v-if="m.key !== 'pnl'" class="link" @click="inspect(m)">
                  {{ m.limit ? '调整' : '设限' }}</button><span v-else>—</span>
              </td>
            </tr>
          </tbody>
        </table>
      </div>
      <template v-else>
        <div class="scroll">
          <table aria-label="风险申请">
            <thead>
              <tr>
                <th>编号</th>
                <th>申请内容</th>
                <th>申请人</th>
                <th>申请时间（北京）</th>
                <th>管理复核</th>
                <th>平台发布</th>
                <th>执行核验</th>
                <th class="last">操作</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="item in data?.items" :key="item.id">
                <td>#{{ item.id }}</td>
                <td>
                  {{ summarize(item.observation, item) }}
                  <small v-if="item.version">v{{ item.version }}</small>
                </td>
                <td>{{ item.proposer }}</td>
                <td>{{ timestamp(item.proposedAt) }}</td>
                <td>{{ states[item.state] }}</td>
                <td class="warn">冻结</td>
                <td v-if="item.desk?.length">
                  {{
                    item.desk.every((c) => c.releasedBy)
                      ? '已解除'
                      : '模拟核验 ' + item.desk.filter((c) => c.at).length + '/' + item.desk.length
                  }}
                  <small v-if="item.desk.some((c) => c.outcome === 'rejected')" class="negative">
                    · 首次被拒 {{ item.desk.filter((c) => c.outcome === 'rejected').length }} 户</small
                  >
                </td>
                <td v-else class="muted">{{ item.kind.startsWith('desk') ? '—' : '未接通' }}</td>
                <td class="last">
                  <button class="link" @click="inspect(undefined, item)">
                    {{ canReview(item) ? '复核' : '详情' }}
                  </button>
                </td>
              </tr>
            </tbody>
          </table>
        </div>
        <p v-if="data && !data.items.length" class="loading">当前范围没有匹配的申请</p>
        <div class="pager">
          <span>共 {{ data?.total ?? '—' }} 条</span
          ><el-pagination
            v-if="data && data.total > 10"
            size="small"
            v-model:current-page="current"
            :page-size="10"
            :total="data.total"
            layout="prev,pager,next"
          />
        </div>
      </template>
      <p class="footnote">
        仅标有“模拟交易”的处置经复核后限制模拟新委托。正式风控执行端未接通。金额按所选币种，手数、报撤单和集中度按所选范围全部投影统计。未决事项保持冻结。
      </p>
    </section>

    <BusinessRows page="risk-control" :day="day" />
  </div>
  <FamilyMonitor
    v-if="monitor"
    :master="monitor.target"
    :currency="monitor.currency"
    :day="monitor.day"
    @close="monitor = undefined"
  />
  <RiskActionDialog v-if="dialog" v-bind="dialog" :trade-day="data?.tradeDay" @close="close" />
</template>
<style scoped>
.phead {
  justify-content: flex-start;
}
.picker {
  width: min(230px, 100%);
}
.currency {
  width: 65px;
}
.basis {
  position: relative;
  padding: 0 var(--pad);
}
.basis .badge {
  position: absolute;
  top: 10px;
  right: calc(var(--pad) + 12px);
}
.tabs {
  display: flex;
  align-items: center;
  gap: 14px;
  margin-right: 12px;
}
.tabs button {
  font-size: 14px;
  font-weight: 560;
  min-height: 33px;
  border-bottom: 2px solid transparent;
}
.tabs button[aria-pressed='true'] {
  color: var(--accent);
  border-color: var(--accent);
}
@media (max-width: 900px) {
  .basis .badge {
    position: static;
    display: inline-block;
    margin-bottom: 12px;
  }
}
@media (max-width: 540px) {
  .picker {
    width: 100%;
  }
}
</style>
