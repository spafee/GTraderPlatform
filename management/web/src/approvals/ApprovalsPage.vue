<script setup lang="ts">
import BusinessRows from '../BusinessRows.vue'
import { computed, ref, shallowRef, watch } from 'vue'
import { RefreshCw, Search } from '@lucide/vue'
import { useRoute, useRouter } from 'vue-router'
import { useRead } from '../useRead'
import { timestamp } from '../format'

const categories = {
  mandate: ['交易权限', '/mandates'],
  rate: ['费率', '/rates'],
  fund: ['资金业务', '/funds'],
  reconcile: ['资金对账', '/reconcile'],
  risk: ['风险处置', '/risk-control'],
  trial: ['结算试算', '/trial'],
  release: ['平台结算', '/release'],
  roll: ['交易日切换', '/rollover'],
  schedule: ['市场计划', '/rollover'],
  posting: ['结算上场', '/rollover'],
  revision: ['结算更正', '/rollover'],
  riskLine: ['市场风险度预警线', '/parameters'],
  lotPolicy: ['市场单笔上限', '/parameters'],
  price: ['结算价', '/reference'],
  policy: ['参数版本', '/policy'],
} as const
const views = { todo: '我的待办', mine: '我的申请', history: '审批记录' }
type View = keyof typeof views
type Kind = keyof typeof categories
type Approval = {
  kind: Kind
  id: string
  target: string
  applicant: string
  reason: string
  at: string
  state: string
  reviewer: string
  note: string
  path: string
  query: Record<string, string>
  reviewedAt: string | null
}
type Result = { items: Approval[]; total: number; at: string } & Record<View, number>
const route = useRoute()
const router = useRouter()
const selected = shallowRef<Approval>()
const applied = computed(() => {
  const { view, kind, q, page } = route.query
  return {
    view: typeof view === 'string' && Object.hasOwn(views, view) ? (view as View) : 'todo',
    kind: typeof kind === 'string' && Object.hasOwn(categories, kind) ? (kind as Kind) : '',
    q: typeof q === 'string' ? q.trim() : '',
    page: typeof page === 'string' && /^[1-9]\d{0,5}$/.test(page) ? Number(page) : 1,
  }
})
const draft = ref({ kind: '', q: '' })
watch(
  applied,
  (state) => {
    draft.value = { kind: state.kind, q: state.q }
    selected.value = undefined
  },
  { immediate: true },
)
const dirty = computed(
  () => draft.value.kind !== applied.value.kind || draft.value.q.trim() !== applied.value.q,
)
const { data, error, refresh } = useRead<Result>(
  computed(() =>
    route.path !== '/approvals'
      ? ''
      : '/api/approvals?' +
        new URLSearchParams({ ...applied.value, page: String(applied.value.page), size: '20' }),
  ),
)
function navigate(view: View, page = 1, filters: { kind: string; q: string } = draft.value) {
  const { kind, q } = filters
  void router
    .replace({
      path: '/approvals',
      query: {
        view,
        kind: kind || undefined,
        q: q.trim() || undefined,
        page: page === 1 ? undefined : String(page),
      },
    })
    .then((failure) => {
      if (failure) {
        draft.value = { kind: applied.value.kind, q: applied.value.q }
        refresh()
      }
    })
}
function destination(item: Approval) {
  if (categories[item.kind]?.[1] !== item.path) return
  return { path: item.path, query: item.query }
}
function follow(item: Approval) {
  const target = destination(item)
  if (target) void router.push(target)
}
</script>
<template>
  <section class="panel approvals">
    <nav aria-label="审批视图">
      <button
        v-for="(name, key) in views"
        :key="key"
        type="button"
        :aria-pressed="key === applied.view"
        @click="navigate(key)"
      >
        {{ name }} <b>{{ data?.[key] ?? '—' }}</b>
      </button>
    </nav>
    <form class="toolbar" @submit.prevent="navigate(applied.view)">
      <select v-model="draft.kind" aria-label="审批业务">
        <option value="">全部业务</option>
        <option v-for="(item, key) in categories" :key="key" :value="key">{{ item[0] }}</option>
      </select>
      <el-input
        aria-label="审批关键词"
        v-model="draft.q"
        :prefix-icon="Search"
        maxlength="60"
        placeholder="编号、对象、申请人、复核人或原因"
        clearable
      />
      <el-button native-type="submit" type="primary">查询</el-button>
      <button type="button" class="link" @click="navigate(applied.view, 1, { kind: '', q: '' })">
        重置
      </button>
      <span class="grow" />
      <small v-if="data" class="muted">查询时点 {{ timestamp(data.at) }} 北京时间</small>
      <button type="button" class="icon" aria-label="刷新审批记录" @click="refresh">
        <RefreshCw :size="16" />
      </button>
    </form>
    <p class="hint" :class="{ warn: dirty }">
      {{
        dirty
          ? '条件已修改，查询后更新结果和计数。'
          : '各项数量按筛选条件及授权范围统计。复核请进入对应业务页，批准后的生效状态以业务回执为准。'
      }}
    </p>
    <div class="scroll">
      <table :aria-label="views[applied.view]">
        <thead>
          <tr>
            <th>业务</th>
            <th>编号</th>
            <th>审批状态</th>
            <th>操作</th>
            <th>申请对象</th>
            <th>申请人</th>
            <th>申请时间（北京）</th>
            <th>申请原因</th>
            <th>复核人</th>
            <th>复核时间（北京）</th>
            <th>复核意见</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="row in data?.items" :key="row.kind + ':' + row.id + ':' + row.at">
            <td>{{ categories[row.kind]?.[0] ?? row.kind }}</td>
            <td class="code">#{{ row.id }}</td>
            <td :class="{ warn: !row.reviewedAt, negative: /驳回|退回|拒绝|冲突/.test(row.state) }">
              {{ row.state }}
            </td>
            <td>
              <button class="link" @click="selected = row">详情</button>
              <button v-if="destination(row)" class="link" @click="follow(row)">
                {{ applied.view === 'todo' ? '前往复核' : '业务页' }}
              </button>
            </td>
            <td class="summary" :title="row.target">{{ row.target || '—' }}</td>
            <td>{{ row.applicant }}</td>
            <td>{{ timestamp(row.at) }}</td>
            <td class="summary" :title="row.reason">{{ row.reason || '—' }}</td>
            <td>{{ row.reviewer || '—' }}</td>
            <td>{{ row.reviewedAt ? timestamp(row.reviewedAt) : '—' }}</td>
            <td class="summary" :title="row.note">{{ row.note || '—' }}</td>
          </tr>
        </tbody>
      </table>
    </div>
    <div v-if="error" class="negative empty" role="alert">
      {{ error }} <button class="link" @click="refresh">重试</button>
    </div>
    <p v-else-if="!data" role="status" class="empty">正在读取审批记录…</p>
    <p v-else-if="!data.total" role="status" class="empty">
      {{ applied.view === 'todo' ? '当前范围暂无可复核事项' : '当前范围没有匹配记录' }}
    </p>
    <div v-else class="pager">
      <span>共 {{ data.total }} 条</span>
      <el-pagination
        size="small"
        :pager-count="5"
        :current-page="applied.page"
        :disabled="dirty"
        :page-size="20"
        :total="data.total"
        layout="prev,pager,next"
        @current-change="(page: number) => navigate(applied.view, page, applied)"
      />
    </div>
    <el-dialog
      v-if="selected"
      :model-value="true"
      append-to-body
      width="min(510px,94vw)"
      title="审批详情"
      @close="selected = undefined"
    >
      <h2>{{ categories[selected.kind]?.[0] ?? selected.kind }} · #{{ selected.id }}</h2>
      <dl>
        <dt>审批状态</dt>
        <dd>{{ selected.state }}</dd>
        <dt>申请对象</dt>
        <dd>{{ selected.target || '—' }}</dd>
        <dt>申请人</dt>
        <dd>{{ selected.applicant }}</dd>
        <dt>申请时间</dt>
        <dd>{{ timestamp(selected.at) }} 北京时间</dd>
        <dt>申请原因</dt>
        <dd>{{ selected.reason || '—' }}</dd>
        <dt>复核人</dt>
        <dd>{{ selected.reviewer || '—' }}</dd>
        <dt>复核时间</dt>
        <dd>{{ selected.reviewedAt ? timestamp(selected.reviewedAt) + ' 北京时间' : '—' }}</dd>
        <dt>复核意见</dt>
        <dd>{{ selected.note || '—' }}</dd>
      </dl>
      <p class="muted">请在业务页核对编号、申请快照和最新状态。审批记录不代表已经生效。</p>
      <template #footer>
        <el-button @click="selected = undefined">关闭</el-button>
        <el-button v-if="destination(selected)" type="primary" @click="follow(selected)"
          >进入业务页</el-button
        >
      </template>
    </el-dialog>

    <BusinessRows page="approvals" />
  </section>
</template>
<style scoped>
@import '../operations/table.css';
nav {
  display: flex;
  gap: 24px;
  border-bottom: 1px solid var(--line);
  padding: 0 var(--pad);
}
nav button {
  display: flex;
  align-items: center;
  gap: 7px;
  border-bottom: 2px solid transparent;
  height: 48px;
  color: var(--text);
}
nav button:hover,
nav button[aria-pressed='true'] {
  color: var(--accent);
  border-color: var(--accent);
  font-weight: 600;
}
nav b {
  font-weight: 500;
  font-size: 12px;
  background: var(--soft);
  border-radius: 7px;
  min-width: 20px;
  padding: 2px 5px;
}
nav [aria-pressed='true'] b {
  background: var(--hi);
}
.toolbar {
  padding: 14px var(--pad);
  font-size: 13px;
}
select {
  height: 32px;
  padding: 4px 9px;
  color: var(--ink);
  background: var(--paper);
  border: 1px solid var(--el-border-color);
  border-radius: 7px;
}
.toolbar .el-input {
  width: 295px;
  max-width: 100%;
}
.hint {
  padding: 10px var(--pad);
  line-height: 1.6;
  font-size: 13px;
  background: var(--soft);
  color: var(--text);
}
.summary {
  max-width: 240px;
  overflow: hidden;
  text-overflow: ellipsis;
}
.link + .link {
  margin-left: 10px;
}
dl {
  display: grid;
  grid-template-columns: auto minmax(0, 1fr);
  gap: 12px;
  margin: 18px 0;
}
dt {
  color: var(--muted);
}
dd {
  margin: 0;
  text-align: right;
  color: var(--ink);
  overflow-wrap: anywhere;
}
@media (max-width: 600px) {
  nav {
    justify-content: space-between;
    gap: 8px;
  }
  nav button {
    height: auto;
    min-height: 46px;
    font-size: 13px;
    gap: 4px;
    flex-wrap: wrap;
  }
  .toolbar .el-input {
    width: 100%;
    order: -1;
  }
  .toolbar small {
    order: 1;
    width: 100%;
  }
}
</style>
