<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { useRouter, useRoute } from 'vue-router'
import { useSession } from '../session'
import { useRead } from '../useRead'
import { useLiveRefresh } from '../live'
import { timestamp } from '../format'
import {
  endpoint,
  hints,
  issue,
  parseRoute,
  routeQuery,
  sources,
  tabs,
  type Kind,
  type Page,
  type View,
  type Source,
} from './model'
import TradeFilters from './TradeFilters.vue'
import TradeTable from './TradeTable.vue'

import ObservedEvents from './ObservedEvents.vue'
const inspecting = shallowRef(false)
const session = useSession()
const observe = computed(
  () =>
    session.user?.dataProfile !== 'runtime' &&
    session.user?.allAccounts &&
    session.can('monitor.read') &&
    session.can('funds.read') &&
    session.can('trades.read'),
)
const router = useRouter(),
  route = useRoute()
const stack = shallowRef<View[]>([])
const allowRun = computed(
  () =>
    session.user?.dataProfile === 'runtime' &&
    !!session.user.businessDay &&
    session.user.allAccounts &&
    !session.user.runAccount &&
    session.can('funds.read') &&
    ['admin', 'viewer'].includes(session.user.role),
)
const view = computed(() =>
  parseRoute(
    session.user?.businessDay
      ? {
          day: session.user.businessDay,
          ...route.query,
          source:
            route.query.source ??
            (allowRun.value && !route.query.account && !route.query.group ? 'run' : 'platform'),
        }
      : route.query,
  ),
)
const kind = computed(() => view.value.kind)
const source = computed(() => view.value.filters.source as Source)
const run = computed(() => source.value === 'run')
const url = computed(() => endpoint(view.value))
const { data: response, error, refresh } = useRead<Page>(url, true)
// Keep scroll position while the same query refreshes. A change of scope,
// mismatched reply or error always removes the old snapshot.
const saved = shallowRef<{ url: string; page: Page }>()
function matches(payload: Page) {
  const f = view.value.filters
  return (
    payload.source === f.source &&
    payload.day === f.day &&
    payload.page === view.value.page &&
    payload.items.every(
      (row) =>
        row.day === f.day &&
        (!f.account || row.account === f.account) &&
        (!f.term || row.term === f.term),
    )
  )
}
watch([response, error, url], ([payload, failure, path]) => {
  if (payload && matches(payload)) saved.value = { url: path, page: payload }
  else if (saved.value?.url !== path || failure || payload) saved.value = undefined
})
const data = computed(() => {
  if (error.value || !url.value) return
  const payload = response.value ?? (saved.value?.url === url.value ? saved.value.page : undefined)
  return payload && matches(payload) ? payload : undefined
})
const failure = computed(
  () =>
    issue(view.value) ||
    error.value ||
    (response.value && !data.value ? '返回来源或日期不符，或超出查询范围，请刷新核对' : ''),
)
const summary = computed(() => (data.value?.total ? data.value.summary : undefined))
const { connected, lastTick } = useLiveRefresh(refresh)
function navigate(next: View) {
  void router.replace({ path: '/trading', query: routeQuery(next) }).then((failure) => {
    if (failure) refresh()
  })
}
function select(next: Kind) {
  if (next === kind.value) return
  const filters = { ...view.value.filters, status: '' }
  if (run.value) {
    filters.side = ''
    if (!['fills', 'changes'].includes(next)) filters.correction = ''
    if (next === 'positions') {
      filters.session = ''
      filters.order = ''
      filters.fill = ''
    }
  }
  navigate({ kind: next, filters, page: 1 })
}
function trace(next: View) {
  stack.value = [...stack.value, view.value]
  navigate(next)
}
function back() {
  const saved = stack.value.at(-1)
  if (!saved) return
  stack.value = stack.value.slice(0, -1)
  navigate(saved)
}
</script>
<template>
  <section class="panel trading">
    <nav aria-label="交易分类">
      <button v-for="(label, id) in tabs" :key="id" :aria-pressed="kind === id" @click="select(id)">
        {{ run && id === 'reconciliation' ? '成交核对' : label }}
      </button>
      <button v-if="observe" @click="inspecting = true">持续交易观测</button>
    </nav>
    <el-dialog
      v-if="observe && inspecting"
      title="持续交易观测"
      v-model="inspecting"
      width="min(1140px,95vw)"
      top="5vh"
      ><ObservedEvents
    /></el-dialog>
    <TradeFilters
      :allow-run="allowRun"
      :runtime="session.user?.dataProfile === 'runtime'"
      :view="view"
      @apply="navigate"
      @refresh="refresh"
    />
    <div class="toolbar snapshot">
      <button v-if="stack.length" class="link" @click="back">返回关联前</button>
      <strong
        >{{
          source === 'platform' && session.user?.dataProfile === 'runtime'
            ? '内部账户 · 离线平台'
            : sources[source] || '来源无效'
        }}
        · {{ view.filters.day }}</strong
      >
      <template v-if="data">
        <span>{{
          data.asOf
            ? (run ? '核账时间 ' : '截止 ') + timestamp(data.asOf) + ' 北京时间'
            : '截止时间不可用'
        }}</span>
        <span v-if="!run || data.cutoff">统一截止序号 {{ data.cutoff || '不可用' }}</span>
        <span v-if="!data.complete" class="warn">局部数据</span>
      </template>
      <span class="grow" />
      <span :class="connected ? 'positive' : 'muted'">{{
        connected ? '更新通知已连接' : '通知未连接，可手动刷新'
      }}</span>
      <span v-if="lastTick" class="muted">最近通知 {{ timestamp(lastTick) }} 北京时间</span>
      <RouterLink
        v-if="source === 'platform' && session.can('monitor.read') && session.user?.allAccounts"
        class="link"
        to="/platform"
        >查看平台接入</RouterLink
      >
    </div>
    <div v-if="summary" class="toolbar stats">
      <span
        >共 <b>{{ data?.total }}</b> 条</span
      >
      <span v-if="summary.quantity"
        >{{ kind === 'orders' ? '委托' : '合计' }} <b>{{ summary.quantity }}</b> 手</span
      >
      <template v-if="kind === 'orders'">
        <span
          >有效成交 <b>{{ summary.filled || '不可用' }}</b> 手</span
        >
        <span
          >已撤 <b>{{ summary.canceled || '不可用' }}</b> 手</span
        >
        <span :class="{ warn: summary.pending }"
          >未决 <b>{{ summary.pending }}</b></span
        >
        <span :class="{ negative: summary.abnormal }"
          >异常 <b>{{ summary.abnormal }}</b></span
        >
      </template>
      <span v-if="kind === 'reconciliation'" :class="{ negative: summary.differences }"
        >待核对 <b>{{ summary.differences }}</b> 条</span
      >
    </div>
    <TradeTable :key="kind" :view="view" :data="data" @trace="trace" />
    <p v-if="failure" class="loading negative" role="alert">
      {{ failure }} <button class="link" @click="refresh">重试</button>
    </p>
    <p v-else-if="!data" role="status" class="loading">正在查询交易记录…</p>
    <p v-else-if="!data.total" role="status" class="loading">
      {{
        run
          ? '当前交易日和筛选范围没有匹配的核账记录。'
          : source === 'platform'
            ? '没有匹配的平台交易记录，请核对离线平台接入、日期和范围。'
            : '当前范围未找到匹配的合成样本。'
      }}统计不可用。
    </p>
    <div v-if="data?.total" class="pager">
      <span>第 {{ view.page }} 页 · 数量单位为手</span>
      <el-pagination
        size="small"
        :pager-count="5"
        :current-page="view.page"
        :page-size="data.size"
        :total="data.total"
        layout="prev,pager,next"
        @current-change="(page: number) => navigate({ ...view, page })"
      />
    </div>
    <p v-if="run" class="muted foot">
      交易按段列示，跨段不合计手数。价格单位为跳。<template v-if="kind === 'events'"
        >更正和冲销结果列于原始事件之后，不代表实际发生时间。</template
      ><template v-if="kind === 'positions' || kind === 'details'"
        >持仓明细按段内先进先出列示剩余手数。</template
      ><template v-if="kind === 'reconciliation'"
        >核对原始成交和观测记录，未接入外部柜台对账单。</template
      ><template v-if="kind === 'events'">按核账记录顺序展示，来源序号仅在各自来源内有效。</template
      ><template v-if="kind === 'changes'">列表显示最终修订，详情可查原始成交与各次更正。</template>
    </p>
    <p v-else class="muted foot">{{ hints[kind] }} 仅离线模拟，不能作为完整持仓或正式结算依据。</p>
  </section>
</template>
<style scoped>
nav {
  display: flex;
  gap: 0 24px;
  flex-wrap: wrap;
  padding: 0 var(--pad);
  border-bottom: 1px solid var(--line);
}
nav button {
  height: 47px;
  white-space: nowrap;
  color: var(--text);
  border-bottom: 2px solid transparent;
}
nav button:hover,
nav button[aria-pressed='true'] {
  border-color: var(--accent);
  font-weight: 600;
  color: var(--accent);
}
.snapshot,
.stats {
  font-size: 13px;
  gap: 6px 18px;
  padding: 10px var(--pad);
  border-top: 1px solid var(--line);
  color: var(--text);
}
.snapshot {
  background: var(--soft);
}
strong,
b {
  color: var(--ink);
}
.stats b {
  font-weight: 600;
  font-variant-numeric: tabular-nums;
  color: inherit;
}
.foot {
  border-top: 1px solid var(--line);
  font-size: 13px;
  padding: 12px var(--pad);
  line-height: 1.65;
}
@media (max-width: 680px) {
  nav {
    display: grid;
    grid-template-columns: repeat(4, minmax(0, 1fr));
    gap: 0;
  }
  nav button {
    font-size: 13px;
    height: 38px;
  }
}
</style>
