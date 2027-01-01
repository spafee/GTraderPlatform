<script setup lang="ts">
import BusinessRows from '../BusinessRows.vue'
import { computed, shallowRef, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import { Plus, Calculator, RefreshCw } from '@lucide/vue'
import { ElMessage } from 'element-plus'
import { api, errorText } from '../api'
import { timestamp } from '../format'
import { useSession } from '../session'
import { useRead } from '../useRead'
import { allowed, fresh, title, price, statusText, types, type Batch, type Rule } from './model'
import { matchedRule } from './model'
import RuleSummary from './RuleSummary.vue'
import RateEditor from './RateEditor.vue'
import RateTrial from './RateTrial.vue'
import './rates.css'
defineProps<{ page: string; admin: boolean }>()
const route = useRoute(),
  session = useSession()
const router = useRouter()
const focus = computed(() => (typeof route.query.id === 'string' ? route.query.id : ''))
function resetFocus() {
  if (focus.value) void router.replace({ query: { ...route.query, id: undefined } })
}
const account = computed(() => (typeof route.query.account === 'string' ? route.query.account : ''))
const q = shallowRef(account.value),
  applied = shallowRef(account.value),
  state = shallowRef(''),
  kind = shallowRef(''),
  pageNo = shallowRef(1)
const url = computed(
  () =>
    '/api/rates?' +
    new URLSearchParams({
      ...(focus.value ? { id: focus.value } : {}),
      state: state.value,
      kind: kind.value,
      q: applied.value,
      page: String(pageNo.value),
      size: '20',
    }),
)
const { data, error, refresh } = useRead<{ items: Batch[]; total: number }>(url)
const selected = shallowRef<Batch>(),
  editing = shallowRef<Rule[]>(),
  trial = shallowRef(false),
  reason = shallowRef(''),
  issue = shallowRef(''),
  busy = shallowRef(false)
function find() {
  applied.value = q.value.trim()
  pageNo.value = 1
  refresh()
}
function clear() {
  q.value = account.value
  kind.value = state.value = ''
  find()
}
watch([account, focus], () => {
  selected.value = editing.value = undefined
  trial.value = false
  clear()
})
function show(batch: Batch) {
  selected.value = batch
  reason.value = ''
  issue.value = ''
}
function canEdit(b: Batch) {
  return session.can('rates.write') && b.rules.every((r) => allowed(r, session.user))
}
function canReview(b: Batch) {
  return (
    session.can('review') &&
    b.proposer !== session.user?.username &&
    b.state === 'pending' &&
    b.rules.every((r) => allowed(r, session.user))
  )
}
async function review(decision: 'approved' | 'rejected') {
  const b = selected.value
  if (!b || busy.value || issue.value || !reason.value.trim()) return
  busy.value = true
  try {
    await api('/api/rates/' + b.id + '/review', {
      method: 'POST',
      body: JSON.stringify({ decision, reason: reason.value.trim() }),
    })
    ElMessage.success(statusText[decision])
    selected.value = undefined
    refresh()
  } catch (e) {
    issue.value = errorText(e)
  } finally {
    busy.value = false
  }
}
function edit(rules: Rule[]) {
  selected.value = undefined
  editing.value = rules
}
function done(saved: boolean) {
  editing.value = undefined
  if (saved) {
    resetFocus()
    q.value = state.value = kind.value = ''
    find()
  } else refresh()
}
const shown = computed(() =>
  data.value?.items.map((b) => ({ b, rule: matchedRule(b, kind.value, applied.value) })),
)
function closeDetail() {
  selected.value = undefined
  refresh()
}
</script>
<template>
  <section class="rate-ui panel">
    <form class="phead rbar filters" role="search" @submit.prevent="find">
      <template v-if="focus"
        ><span>申请 #{{ focus }}</span
        ><button type="button" class="link" @click="resetFocus">清除定位</button></template
      >
      <input v-model="q" maxlength="80" placeholder="账户、对象、申请人或原因" aria-label="搜索费率" />
      <select v-model="kind" aria-label="参数类别" @change="find">
        <option value="">全部类别</option>
        <option v-for="(v, k) in types" :key="k" :value="k">{{ v }}</option>
      </select>
      <select v-model="state" aria-label="复核状态" @change="find">
        <option value="">全部状态</option>
        <option v-for="(v, k) in statusText" :key="k" :value="k">{{ v }}</option>
      </select>
      <el-button native-type="submit">查询</el-button
      ><el-button
        :icon="RefreshCw"
        aria-label="清除筛选并刷新"
        @click="focus ? resetFocus() : clear()"
      />
      <span class="grow" />
      <el-button :icon="Calculator" @click="trial = true">参数试算</el-button>
      <el-button
        v-if="session.can('rates.write')"
        type="primary"
        :icon="Plus"
        @click="edit([fresh(account, !!session.user?.allAccounts)])"
        >新增申请</el-button
      >
    </form>
    <div class="scroll">
      <table aria-label="费率申请历史">
        <thead>
          <tr>
            <th>申请编号</th>
            <th>类别与对象</th>
            <th>参数</th>
            <th>生效区间</th>
            <th>版本</th>
            <th>申请人</th>
            <th>复核状态</th>
            <th>操作</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="{ b, rule } in shown" :key="b.id">
            <td>#{{ b.id }}</td>
            <td>
              {{ title(rule) }}
              <span v-if="b.rules.length > 1" class="muted">（全批 {{ b.rules.length }} 项）</span>
            </td>
            <td>{{ price(rule) }}</td>
            <td>{{ rule.start }} 至 {{ rule.end || '长期' }}</td>
            <td>v{{ rule.version }}</td>
            <td>{{ b.proposer }}</td>
            <td
              :class="{
                positive: b.state === 'approved',
                warn: b.state === 'pending',
                negative: b.state === 'rejected',
              }"
            >
              {{ statusText[b.state] }}
            </td>
            <td>
              <button class="link" @click="show(b)">{{ canReview(b) ? '复核' : '详情' }}</button>
            </td>
          </tr>
        </tbody>
      </table>
    </div>
    <p v-if="error" role="alert" class="loading">
      {{ error }} <button class="link" @click="refresh">重试</button>
    </p>
    <p v-else-if="!data?.items.length" role="status" class="loading">
      {{ data ? '暂无匹配的费率申请' : '正在读取费率申请…' }}
    </p>
    <div class="pager">
      <span>共 {{ data?.total ?? '—' }} 批</span>
      <el-pagination
        v-if="data && data.total > 20"
        size="small"
        v-model:current-page="pageNo"
        :page-size="20"
        :total="data.total"
        layout="prev,pager,next"
      />
    </div>
    <p class="note">
      已通过的规则按交易日参与试算。开户草稿不参与计算。实际执行版本以分市场调度的交易端回执为准。
    </p>

    <BusinessRows page="rates" />
  </section>
  <el-dialog
    v-if="selected"
    :model-value="true"
    width="min(680px,94vw)"
    :title="'费率申请 #' + selected.id"
    :show-close="!busy"
    :close-on-press-escape="!busy"
    :close-on-click-modal="false"
    @close="closeDetail"
  >
    <div class="rate-ui">
      <p>
        {{ statusText[selected.state] }}　{{ selected.proposer }} · {{ timestamp(selected.at) }}（北京）
      </p>
      <p>申请原因　{{ selected.reason }}</p>
      <template v-for="(rule, i) in selected.rules" :key="i">
        <div class="rbar">
          第 {{ i + 1 }} 项 · v{{ rule.version }}
          <button
            v-if="
              selected.state === 'approved' && session.can('rates.write') && allowed(rule, session.user)
            "
            class="link"
            @click="edit([rule])"
          >
            调整此项
          </button>
        </div>
        <RuleSummary :rule="rule" />
      </template>
      <template v-if="selected.reviewedAt">
        <p>复核人　{{ selected.reviewer }} · {{ timestamp(selected.reviewedAt) }}（北京）</p>
        <p>复核意见　{{ selected.decisionReason }}</p>
      </template>
      <p v-else-if="selected.proposer === session.user?.username" class="muted">
        须由其他有复核权限的操作员处理。
      </p>
      <label v-if="canReview(selected)" class="reason"
        >复核意见<input v-model="reason" :disabled="busy || !!issue" maxlength="200"
      /></label>
      <p v-if="issue" role="alert" class="negative">{{ issue }}</p>
      <div class="rbar end">
        <el-button :disabled="busy" @click="closeDetail">关闭</el-button>
        <el-button v-if="selected.state === 'pending'" :disabled="busy" @click="trial = true"
          >试算本次调整</el-button
        >
        <el-button
          v-if="selected.state === 'approved' && canEdit(selected) && selected.rules.length > 1"
          type="primary"
          @click="edit(selected.rules)"
          >批量调整</el-button
        >
        <template v-if="canReview(selected)"
          ><el-button :disabled="!reason.trim() || busy || !!issue" @click="review('rejected')"
            >驳回</el-button
          >
          <el-button
            type="primary"
            :disabled="!reason.trim() || !!issue"
            :loading="busy"
            @click="review('approved')"
            >复核通过</el-button
          ></template
        >
      </div>
    </div></el-dialog
  >
  <RateEditor v-if="editing" :rules="editing" @done="done" />
  <RateTrial v-if="trial" :account="account" :batch="selected?.id" @close="trial = false" />
</template>
<style scoped>
.filters {
  justify-content: flex-start;
  padding-block: 12px;
}
.filters input {
  width: 210px;
}
.rate-ui td:last-child,
.rate-ui th:last-child {
  position: sticky;
  right: 0;
  background: var(--paper);
  border-left: 1px solid var(--line);
}
.rate-ui th:last-child {
  background: var(--soft);
}
@media (max-width: 520px) {
  .filters input {
    width: 100%;
  }
  .filters .grow {
    display: none;
  }
}
</style>
