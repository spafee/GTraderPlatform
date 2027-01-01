<script setup lang="ts">
import { computed, inject, shallowRef, watch } from 'vue'
import { routeLocationKey } from 'vue-router'
import { ElMessage } from 'element-plus'
import { api, errorText } from '../api'
import { useRead } from '../useRead'
import { useSession } from '../session'
import type { RecordRow } from './schema'
const props = defineProps<{ setting: 'maxLots' | 'riskAlert' }>()
const risk = props.setting === 'riskAlert'
const endpoint = risk ? '/api/policy/market-risk' : '/api/policy/market-lots'
const title = risk ? '市场风险度预警线' : '市场单笔上限'
interface Version {
  id: string
  market: string
  day: string
  draft: number
  base: string
  prior: number | string
  lots: number | null
  threshold: string | null
  state: 'pending' | 'approved' | 'rejected'
  latest: boolean
  applicant: string
  reason: string
  reviewer: string
  note: string
}
type Action =
  { mode: 'submit'; row: RecordRow } | { mode: 'review' | 'rollback' | 'detail'; row: Version }
const route = inject(routeLocationKey, undefined)
const session = useSession()
const enabled = computed(() => session.can('monitor.read') && session.can('reference.read'))
const canApply = computed(() => enabled.value && session.can('system.write'))
const filter = shallowRef('')
const page = shallowRef(1)
watch(
  () => (risk ? route?.query.riskLine : route?.query.lotReview),
  (id) => {
    filter.value = typeof id === 'string' ? id : ''
    page.value = 1
  },
  { immediate: true },
)
const path = computed(() =>
  enabled.value
    ? endpoint +
      '?' +
      new URLSearchParams({
        page: String(page.value),
        size: '5',
        ...(filter.value ? { id: filter.value } : {}),
      })
    : '',
)
const { data, error, refresh } = useRead<{ items: Version[]; total: number }>(path)
const selected = shallowRef<Action>()
const busy = shallowRef(false)
const reason = shallowRef('')
const failure = shallowRef('')
const titles = {
  submit: '申请发布' + title,
  review: '复核' + title,
  rollback: '申请回退' + title,
  detail: title + '记录',
}
const states = { pending: '待复核', approved: '已通过', rejected: '已驳回' }
function cap(n: number | string | null) {
  if (n == null) return '不可用'
  if (n === 0 || n === '0') return risk ? '无额外预警线' : '无额外上限'
  return n + (risk ? '%' : ' 手')
}
function canReview(row: Version) {
  return row.state === 'pending' && session.can('review') && row.applicant !== session.user?.username
}
function open(action: Action) {
  selected.value = action
  failure.value = ''
  reason.value = ''
}
function submit(row: RecordRow) {
  if (canApply.value && row.fields.setting === props.setting) open({ mode: 'submit', row })
}
defineExpose({ submit, canApply })
function reset() {
  page.value = 1
  filter.value = ''
  refresh()
}
async function commit(decision: 'approved' | 'rejected' = 'approved') {
  const action = selected.value
  if (!action || action.mode === 'detail' || !reason.value.trim() || busy.value) return
  busy.value = true
  try {
    const body =
      action.mode === 'review'
        ? { decision }
        : action.mode === 'submit'
          ? { market: action.row.fields.market, day: action.row.fields.day, draft: action.row.version }
          : { market: action.row.market, day: action.row.day, source: action.row.id }
    const url = endpoint + (action.mode === 'review' ? '/' + action.row.id + '/review' : '')
    await api(url, { method: 'POST', body: JSON.stringify({ ...body, reason: reason.value.trim() }) })
    ElMessage.success(
      action.mode === 'review'
        ? decision === 'approved'
          ? '已通过，按交易日执行'
          : '已驳回，原限制不变'
        : '已提交，等待另一人复核',
    )
    selected.value = undefined
    reset()
  } catch (e) {
    failure.value = errorText(e)
    refresh()
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <section v-if="enabled" :aria-label="title" class="limits">
    <div class="toolbar">
      <strong>{{ title }} · 模拟交易</strong
      ><button class="link" @click="reset">{{ filter ? '查看全部版本' : '刷新版本' }}</button>
    </div>
    <p v-if="risk" class="muted">
      按账户同币种持仓保证金与动态权益计算。仅对持仓市场预警，不拦截委托。回退也须复核。
    </p>
    <p v-else class="muted">
      复核通过后，从指定交易日起约束新委托。合约和账户限制仍适用。回退也须复核。
    </p>
    <p v-if="error" role="alert">{{ error }}</p>
    <template v-else-if="data">
      <p v-if="!data.items.length" class="muted">暂无匹配的发布申请</p>
      <div v-for="row in data.items" :key="row.id" class="line">
        <strong>#{{ row.id }} · {{ row.market }} · {{ row.day }}</strong>
        <span class="num">{{ cap(row.prior) }} → {{ cap(risk ? row.threshold : row.lots) }}</span>
        <span>{{ row.applicant }} · {{ states[row.state] }}</span>
        <div>
          <button class="link" @click="open({ mode: canReview(row) ? 'review' : 'detail', row })">
            {{ canReview(row) ? '复核' : '查看' }}
          </button>
          <button v-if="row.latest && canApply" class="link" @click="open({ mode: 'rollback', row })">
            回退
          </button>
        </div>
      </div>
      <el-pagination
        v-if="data.total > 5"
        v-model:current-page="page"
        :page-size="5"
        :total="data.total"
        layout="prev,pager,next"
        :pager-count="5"
      />
    </template>
    <el-dialog
      v-if="selected"
      :model-value="true"
      :title="titles[selected.mode]"
      width="min(450px,94vw)"
      :show-close="!busy"
      :close-on-click-modal="false"
      :close-on-press-escape="!busy"
      append-to-body
      @close="selected = undefined"
    >
      <template v-if="selected.mode === 'submit'">
        <strong
          >{{ selected.row.fields.market }} · {{ selected.row.fields.day }} 起 ·
          {{ cap(selected.row.fields.value) }}</strong
        >
        <p>按草稿 v{{ selected.row.version }} 提交，既有委托不变。</p>
      </template>
      <template v-else>
        <strong>{{ selected.row.market }} · {{ selected.row.day }} · #{{ selected.row.id }}</strong>
        <p v-if="selected.mode === 'rollback'">
          回退至 {{ cap(selected.row.prior) }}，该市场后续日期的其他版本不变。
        </p>
        <p v-else>
          {{ selected.row.draft ? '发布草稿 v' + selected.row.draft : '回退版本 #' + selected.row.base }}
          · {{ cap(selected.row.prior) }} → {{ cap(risk ? selected.row.threshold : selected.row.lots) }}
        </p>
        <p>{{ selected.row.applicant }} 申请 · {{ selected.row.reason }}</p>
        <p v-if="selected.row.reviewer">{{ selected.row.reviewer }} 复核 · {{ selected.row.note }}</p>
      </template>
      <el-input
        v-if="selected.mode !== 'detail'"
        v-model="reason"
        maxlength="200"
        :aria-label="risk ? '预警线变更原因' : '上限变更原因'"
        placeholder="填写申请原因或复核意见"
      />
      <p v-if="failure" role="alert">{{ failure }}</p>
      <template #footer>
        <el-button :disabled="busy" @click="selected = undefined">关闭</el-button>
        <el-button
          v-if="selected.mode === 'review'"
          :disabled="busy || !reason.trim()"
          @click="commit('rejected')"
          >驳回</el-button
        >
        <el-button
          v-if="selected.mode !== 'detail'"
          type="primary"
          :disabled="busy || !reason.trim() || !!failure"
          @click="commit()"
          >{{ selected.mode === 'review' ? '确认通过' : '提交申请' }}</el-button
        >
      </template>
    </el-dialog>
  </section>
</template>
<style scoped>
.limits {
  padding: 12px var(--pad);
  font-size: 13px;
  border-bottom: 1px solid var(--line);
}
.line {
  display: grid;
  grid-template-columns: 1.5fr 1.3fr 1fr auto;
  gap: 10px;
  align-items: center;
  border-top: 1px solid var(--line);
  padding: 7px 0;
  overflow-wrap: anywhere;
}
.line div {
  display: flex;
  gap: 10px;
}
@media (max-width: 760px) {
  .line {
    grid-template-columns: 1fr auto;
  }
}
</style>
