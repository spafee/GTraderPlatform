<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { ElMessage } from 'element-plus'
import { api, errorText } from '../api'
import { useSession } from '../session'
import { useRead } from '../useRead'

const props = defineProps<{ revision: number; focus: string }>()
const emit = defineEmits<{ changed: [] }>()
const session = useSession()
const visible = computed(() => session.can('review') || session.can('reference.write'))
const states = { pending: '待复核', approved: '已通过', rejected: '已驳回', stale: '已替代' }
interface Price {
  id: string
  contract: string
  day: string
  draft: number
  base: number
  prevclose: string
  prevsettle: string
  settlement: string
  current: string | null
  currentVersion: number | null
  applicant: string
  reason: string
  state: keyof typeof states
  reviewer: string
  note: string
}
const checked = shallowRef<Price[]>([])
const batch = shallowRef<Price[]>([])
function toggle(row: Price) {
  if (checked.value.some((item) => item.id === row.id))
    checked.value = checked.value.filter((item) => item.id !== row.id)
  else if (canReview(row) && checked.value.length < 100) checked.value = [...checked.value, row]
}
function clearBatch() {
  checked.value = []
  batch.value = []
}
function openBatch() {
  if (checked.value.length < 2 || busy.value) return
  batch.value = checked.value.slice()
  reason.value = ''
  failure.value = ''
}
async function submitBatch(decision: 'approved' | 'rejected') {
  const rows = batch.value
  if (busy.value || failure.value || !reason.value.trim() || rows.length < 2 || !rows.every(canReview))
    return
  busy.value = true
  try {
    await api('/api/price-reviews/batch', {
      method: 'POST',
      body: JSON.stringify({ ids: rows.map((r) => r.id), decision, reason: reason.value.trim() }),
    })
    ElMessage.success(rows.length + ' 条结算价' + (decision === 'approved' ? '已发布' : '已驳回'))
    page.value = 1
    reload()
  } catch (e) {
    failure.value = errorText(e) + '。请关闭后刷新，核对复核记录。'
    checked.value = []
  } finally {
    busy.value = false
  }
}
const page = shallowRef(1)
const tab = shallowRef<'pending' | 'history' | 'all'>('pending')
watch(
  () => props.focus,
  (id) => {
    clearBatch()
    tab.value = id ? 'all' : 'pending'
    page.value = 1
  },
  { immediate: true },
)
const path = computed(() =>
  visible.value
    ? '/api/price-reviews?' +
      new URLSearchParams({
        state: tab.value,
        page: String(page.value),
        size: '5',
        ...(tab.value === 'all' ? { id: props.focus } : {}),
      })
    : '',
)
const { data, error, refresh } = useRead<{ total: number; items: Price[] }>(path)
const selected = shallowRef<Price>()
const reason = shallowRef('')
const busy = shallowRef(false)
const failure = shallowRef('')
function changeTab(next: 'pending' | 'history') {
  clearBatch()
  tab.value = next
  page.value = 1
}
function reload() {
  clearBatch()
  refresh()
  emit('changed')
}
watch(
  () => props.revision,
  () => {
    clearBatch()
    page.value = 1
    refresh()
  },
)
function open(row: Price) {
  selected.value = row
  reason.value = ''
  failure.value = ''
}
function canReview(row: Price) {
  return row.state === 'pending' && session.can('review') && session.user?.username !== row.applicant
}
async function review(decision: 'approved' | 'rejected') {
  const row = selected.value
  if (!row || !canReview(row) || busy.value || !reason.value.trim()) return
  busy.value = true
  try {
    await api('/api/price-reviews/' + row.id + '/review', {
      method: 'POST',
      body: JSON.stringify({ decision, reason: reason.value.trim() }),
    })
    selected.value = undefined
    ElMessage.success(decision === 'approved' ? '结算价已生效' : '已驳回，生效价不变')
    if (page.value > 1 && data.value?.items.length === 1) page.value--
    reload()
  } catch (e) {
    failure.value = errorText(e)
    reload()
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <section v-if="visible" class="prices" aria-label="结算价复核">
    <div class="toolbar">
      <strong>结算价复核</strong>
      <button class="link" :aria-pressed="tab === 'pending'" @click="changeTab('pending')">
        待复核
      </button>
      <button class="link" :aria-pressed="tab === 'history'" @click="changeTab('history')">
        复核记录
      </button>
      <span v-if="tab === 'all'">申请 #{{ focus }}</span>
      <button class="link" @click="reload">刷新价格</button>
      <template v-if="checked.length">
        <button class="link" @click="clearBatch">清空选择</button>
        <el-button size="small" type="primary" :disabled="checked.length < 2 || busy" @click="openBatch"
          >批量复核（{{ checked.length }}）</el-button
        >
      </template>
    </div>
    <p v-if="error" role="alert">{{ error }}</p>
    <template v-else-if="data">
      <p v-if="!data.total" class="muted">暂无匹配的价格申请</p>
      <div v-for="r in data.items" :key="r.id" class="line">
        <strong
          ><input
            v-if="tab === 'pending' && canReview(r)"
            type="checkbox"
            :aria-label="'选择 ' + r.contract + ' ' + r.day"
            :checked="checked.some((item) => item.id === r.id)"
            :disabled="busy || (checked.length >= 100 && !checked.some((item) => item.id === r.id))"
            @change="toggle(r)"
          />{{ r.contract }} · {{ r.day }}</strong
        >
        <span class="num">生效 {{ r.current ?? '缺价' }}　申请 {{ r.settlement }}</span>
        <span>{{ r.applicant }} · {{ states[r.state] }}</span>
        <button class="link" @click="open(r)">{{ canReview(r) ? '复核' : '查看' }} #{{ r.id }}</button>
      </div>
      <el-pagination
        v-if="data.total > 5"
        v-model:current-page="page"
        :total="data.total"
        :page-size="5"
        layout="prev,pager,next"
        :pager-count="5"
      />
    </template>
    <el-dialog
      v-if="batch.length"
      :model-value="true"
      title="批量复核结算价"
      width="min(640px,94vw)"
      append-to-body
      :show-close="!busy"
      :close-on-click-modal="false"
      :close-on-press-escape="!busy"
      @close="batch = []"
    >
      <p>共 {{ batch.length }} 条，任一条校验失败则整批不生效。已完成的结算须另行更正。</p>
      <div class="checklist">
        <article v-for="row in batch" :key="row.id">
          <strong>#{{ row.id }} · {{ row.contract }} · {{ row.day }} · 草稿 v{{ row.draft }}</strong>
          <div>
            生效 {{ row.current ?? '缺价' }}　申请 <b>{{ row.settlement }}</b>　昨收
            {{ row.prevclose }}　昨结 {{ row.prevsettle }}
          </div>
          <div>{{ row.applicant }} · {{ row.reason }}</div>
        </article>
      </div>
      <el-input
        v-model="reason"
        :disabled="busy || !!failure"
        aria-label="批量复核意见"
        placeholder="填写本批复核意见"
        maxlength="200"
      />
      <p v-if="failure" role="alert">{{ failure }}</p>
      <template #footer>
        <el-button :disabled="busy" @click="batch = []">关闭</el-button>
        <el-button :disabled="busy || !reason.trim() || !!failure" @click="submitBatch('rejected')"
          >整批驳回</el-button
        >
        <el-button
          type="primary"
          :disabled="busy || !reason.trim() || !!failure"
          @click="submitBatch('approved')"
          >整批通过并生效</el-button
        >
      </template>
    </el-dialog>
    <el-dialog
      v-if="selected"
      :model-value="true"
      :title="'结算价申请 #' + selected.id"
      width="min(460px,94vw)"
      append-to-body
      :show-close="!busy"
      :close-on-click-modal="false"
      :close-on-press-escape="!busy"
      @close="selected = undefined"
    >
      <strong>{{ selected.contract }} · {{ selected.day }} · 录入版本 v{{ selected.draft }}</strong>
      <p>前收盘 {{ selected.prevclose }}　前结算 {{ selected.prevsettle }}</p>
      <p>
        当前生效价 {{ selected.current ?? '缺价' }}　申请价 <strong>{{ selected.settlement }}</strong>
      </p>
      <p>{{ selected.applicant }} 申请 · {{ selected.reason }}</p>
      <p v-if="selected.state !== 'pending'">
        {{ states[selected.state] }} · {{ selected.reviewer }} {{ selected.note }}
      </p>
      <p v-else-if="session.user?.username === selected.applicant">须由其他复核人处理</p>
      <template v-if="canReview(selected)">
        <p>通过后供后续结算取数。已完成的结算须另行办理更正。</p>
        <el-input
          v-model="reason"
          aria-label="结算价复核意见"
          placeholder="填写复核意见"
          maxlength="200"
        />
      </template>
      <p v-if="failure" role="alert">{{ failure }}</p>
      <template #footer>
        <el-button :disabled="busy" @click="selected = undefined">关闭</el-button>
        <template v-if="canReview(selected)">
          <el-button :disabled="busy || !reason.trim()" @click="review('rejected')">驳回</el-button>
          <el-button
            type="primary"
            :disabled="busy || !reason.trim() || !!failure"
            @click="review('approved')"
            >通过并生效</el-button
          >
        </template>
      </template>
    </el-dialog>
  </section>
</template>
<style scoped>
.checklist {
  max-height: 42vh;
  overflow: auto;
  margin-bottom: 12px;
}
.checklist article {
  padding: 8px 0;
  border-top: 1px solid var(--line);
  line-height: 1.65;
  overflow-wrap: anywhere;
  font-variant-numeric: tabular-nums;
}
.prices {
  padding: 12px var(--pad);
  border-bottom: 1px solid var(--line);
  font-size: 13px;
}
.line {
  display: grid;
  grid-template-columns: 1.1fr 1.6fr 1fr auto;
  gap: 8px;
  align-items: center;
  padding: 8px 0;
  border-top: 1px solid var(--line);
  overflow-wrap: anywhere;
}
.line button {
  justify-self: end;
}
button[aria-pressed='true'] {
  font-weight: 700;
  text-decoration: underline;
  text-underline-offset: 5px;
}
@media (max-width: 740px) {
  .line {
    grid-template-columns: minmax(0, 1fr) auto;
  }
  .line span.num {
    grid-row: 2;
    grid-column: 1/-1;
  }
}
</style>
