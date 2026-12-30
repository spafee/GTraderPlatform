<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { BookMarked, Download, ListChecks, RefreshCw } from '@lucide/vue'
import { useRead } from '../useRead'
import { useSession } from '../session'
import { copy, fresh, issue, type Kind, type Query, type Options, type Request } from './model'
import { useReportQuery } from './useQuery'
import ReportFilters from './ReportFilters.vue'
import ReportResults from './ReportResults.vue'
import ReportPlans from './ReportPlans.vue'
import ReportJobs from './ReportJobs.vue'

const session = useSession()
const {
  data: options,
  error: directoryError,
  refresh,
} = useRead<Options>(shallowRef('/api/reports/options'))
const { applied, result, error } = useReportQuery()
const kind = computed(() => options.value?.kinds.find((item) => item.key === applied.value?.query.kind))
const canExport = computed(() => !!options.value?.canExport && session.can('report.export'))
const mode = shallowRef<'plans' | 'export' | 'jobs'>()
const parent = shallowRef<Request>()
const dirty = shallowRef(false)
const warning = shallowRef('')
function apply(raw: Query) {
  const q = copy(raw)
  mode.value = undefined
  const match = options.value?.kinds.find((item) => item.key === q.kind)
  warning.value = match ? issue(q, match) : '该方案的报表当前不可用'
  if (warning.value) return
  dirty.value = false
  parent.value = undefined
  applied.value = { query: q, revision: '', page: 1 }
}
function select(k: Kind) {
  const next = fresh(k, session.user?.businessDay)
  const prior = applied.value?.query
  if (prior && !prior.detail) {
    next.from = prior.from
    next.to = prior.to
    for (const key of ['groupType', 'group', 'account']) {
      if (
        prior.kind.startsWith('run') === k.key.startsWith('run') &&
        prior.filters[key] &&
        k.dimensions.some((col) => col.key === key)
      )
        next.filters[key] = prior.filters[key]
    }
  }
  apply(next)
}
function dive(query: Query) {
  if (!result.value || !applied.value || dirty.value) return
  parent.value = { ...applied.value, revision: result.value.revision }
  applied.value = { query: copy(query), page: 1, revision: result.value.revision }
}
function back() {
  if (!parent.value) return
  applied.value = parent.value
  parent.value = undefined
  dirty.value = false
}
function page(index: number) {
  if (!result.value || !applied.value || dirty.value) return
  applied.value = { ...applied.value, page: index, revision: result.value.revision }
}
watch(options, (value) => {
  if (value?.kinds.length) apply(fresh(value.kinds[0], session.user?.businessDay))
  else applied.value = undefined
})
</script>
<template>
  <div class="stack reports">
    <section class="panel">
      <nav aria-label="报表分类">
        <button
          v-for="item in options?.kinds"
          :key="item.key"
          type="button"
          :aria-pressed="kind?.key === item.key"
          @click="select(item)"
        >
          {{ item.label }}
        </button>
      </nav>
      <template v-if="applied && kind && options">
        <ReportFilters
          :key="kind.key"
          :kind="kind"
          :applied="applied.query"
          :groups="options.groups"
          @apply="apply"
          @dirty="dirty = $event"
        />
        <div class="bar tools">
          <button v-if="parent" class="link" @click="back">返回上级汇总</button>
          <span class="muted">离线报表 · 仅显示授权范围</span>
          <span class="grow" />
          <el-button :icon="BookMarked" @click="mode = 'plans'">查询方案</el-button>
          <template v-if="canExport">
            <el-button :icon="ListChecks" @click="mode = 'jobs'">任务中心</el-button>
            <el-button :icon="Download" :disabled="dirty || !result?.total" @click="mode = 'export'"
              >导出 Excel</el-button
            >
          </template>
        </div>
        <p v-if="warning" role="alert" class="hint inset negative">{{ warning }}</p>
      </template>
      <div v-else-if="directoryError" class="negative inset" role="alert">
        {{ directoryError }} <button class="link" @click="refresh"><RefreshCw :size="16" />重试</button>
      </div>
      <div v-else class="inset muted" role="status">
        {{ options ? '当前权限没有可查询报表' : '正在读取报表目录…' }}
      </div>
    </section>
    <template v-if="applied && kind && options">
      <ReportResults
        :key="kind.key"
        :kind="kind"
        :query="applied.query"
        :result="result"
        :error="error"
        :dirty="dirty"
        @drill="dive"
        @page="page"
        @refresh="apply(applied.query)"
      />
      <ReportPlans
        v-if="mode === 'plans'"
        :kinds="options.kinds"
        :query="dirty || !result ? undefined : applied.query"
        @close="mode = undefined"
        @apply="apply"
      />
      <ReportJobs
        v-if="(mode === 'jobs' || mode === 'export') && canExport"
        :kinds="options.kinds"
        :source="mode === 'export' && result ? { query: applied.query, result } : undefined"
        @close="mode = undefined"
      />
    </template>
  </div>
</template>
<style scoped>
@import './report.css';
nav {
  display: flex;
  flex-wrap: wrap;
  gap: 0 20px;
  padding: 0 var(--pad);
  border-bottom: 1px solid var(--line);
}
nav button {
  padding: 0 2px;
  min-height: 44px;
  color: var(--text);
  border-bottom: 2px solid transparent;
}
nav button[aria-pressed='true'],
nav button:hover {
  font-weight: 600;
  color: var(--accent);
  border-color: var(--accent);
}
.tools {
  padding: 11px var(--pad);
  border-top: 1px solid var(--line);
}
@media (max-width: 650px) {
  nav {
    display: grid;
    grid-template-columns: repeat(3, minmax(0, 1fr));
    gap: 0 8px;
  }
  nav button {
    font-size: 13px;
    min-height: 36px;
  }
  .tools .muted {
    width: 100%;
  }
}
</style>
