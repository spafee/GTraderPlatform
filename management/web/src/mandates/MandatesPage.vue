<script setup lang="ts">
import BusinessRows from '../BusinessRows.vue'
import { computed, ref, shallowRef, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import { FileCheck2, Plus, RefreshCw } from '@lucide/vue'
import { api, errorText } from '../api'
import { useRead } from '../useRead'
import { useSession } from '../session'
import AccountPicker from '../shared/AccountPicker.vue'
import Proposal from './Proposal.vue'
import TradingBook from './TradingBook.vue'
import TraderDevices from './TraderDevices.vue'
import FamilyAdmission from './FamilyAdmission.vue'
import Trial from './Trial.vue'
import Decision from './Decision.vue'
import { origin, states, validity, policySummary, when, type Entry, type Overview } from './model'

const session = useSession()
const route = useRoute()
const router = useRouter()
const focus = computed(() => (typeof route.query.id === 'string' ? route.query.id : ''))
function resetFocus() {
  if (focus.value) void router.replace({ query: { ...route.query, id: undefined } })
}
const account = ref('')
watch(
  () => route.query.account,
  (q) => {
    account.value = typeof q === 'string' ? q : ''
  },
  { immediate: true },
)
const activeDay = computed(() => session.user?.businessDay ?? '2026-12-25')
const day = ref(activeDay.value)
const state = ref('')
const page = ref(1)
const dialog = ref<'template' | 'proposal' | 'trial' | 'family' | 'devices' | 'book'>()
const selected = shallowRef<Entry>()
watch([account, day, state, focus], () => (page.value = 1), { flush: 'sync' })
watch(focus, () => close(false))
const path = computed(() =>
  day.value
    ? '/api/mandates?' +
      new URLSearchParams({
        ...(focus.value ? { id: focus.value } : {}),
        account: account.value,
        day: day.value,
        state: state.value,
        page: String(page.value),
      })
    : '',
)
const { data, error, refresh } = useRead<Overview>(path)
function close(reload: boolean) {
  selected.value = undefined
  dialog.value = undefined
  if (reload) {
    resetFocus()
    page.value = 1
    refresh()
  }
}
const revoking = shallowRef<{ entry: Entry; day: string }>()
const reason = ref(''),
  warning = ref(''),
  busy = ref(false)
function cancelRevocation() {
  revoking.value = undefined
  refresh()
}
function beginRevoke(entry: Entry) {
  reason.value = ''
  warning.value = ''
  revoking.value = { entry, day: day.value }
}
watch([account, day], () => {
  revoking.value = undefined
})
async function revoke() {
  const original = revoking.value
  if (!original || busy.value || warning.value || !reason.value.trim()) return
  busy.value = true
  try {
    await api('/api/mandates', {
      method: 'POST',
      body: JSON.stringify({
        revokes: original.entry.id,
        accounts: [original.entry.account],
        from: original.day,
        reason: reason.value.trim(),
      }),
    })
    revoking.value = undefined
    state.value = ''
    close(true)
  } catch (e) {
    warning.value = errorText(e) + '。请关闭并刷新申请记录，核实结果后再操作。'
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <div class="stack">
    <el-dialog
      v-if="revoking"
      :model-value="true"
      title="撤销账户全部授权"
      width="min(480px,94vw)"
      :close-on-click-modal="false"
      :show-close="!busy"
      :close-on-press-escape="!busy"
      @close="revoking = undefined"
    >
      <p>账户 {{ revoking.entry.account }} · 原授权 #{{ revoking.entry.id }}</p>
      <p>
        复核通过后，自
        {{ revoking.day }} 起撤销该账户全部交易与资金权限，包括此前批准的未来授权。历史记录保留。
      </p>
      <el-input
        v-model="reason"
        type="textarea"
        aria-label="撤销原因"
        maxlength="200"
        placeholder="填写撤销原因"
        :disabled="busy"
      />
      <p v-if="warning" role="alert" class="warn">{{ warning }}</p>
      <template #footer
        ><el-button :disabled="busy" @click="cancelRevocation">关闭</el-button
        ><el-button type="danger" :loading="busy" :disabled="!!warning || !reason.trim()" @click="revoke"
          >提交撤销申请</el-button
        ></template
      >
    </el-dialog>
    <section class="panel scope">
      <div class="toolbar">
        <AccountPicker v-model="account" label="选择交易账户" />
        <label>生效查询日<input v-model="day" type="date" aria-label="生效查询日" /></label>
        <el-button :disabled="!account || !data" :icon="FileCheck2" @click="dialog = 'trial'"
          >权限试算</el-button
        >
        <el-button
          v-if="
            session.admin &&
            session.user?.allAccounts &&
            session.can('rates.read') &&
            session.can('funds.read')
          "
          :disabled="!account || !data"
          @click="dialog = 'family'"
          >核心联验</el-button
        >
        <el-button
          v-if="
            session.admin &&
            session.user?.allAccounts &&
            session.can('rates.read') &&
            session.can('funds.read') &&
            session.can('trades.read')
          "
          :disabled="!account || !data || day !== activeDay"
          @click="dialog = 'book'"
          >模拟资金核对</el-button
        >
        <el-button
          v-if="session.user?.allAccounts && (session.admin || session.can('review'))"
          @click="dialog = 'devices'"
          >交易员登录限制</el-button
        >
        <span class="grow" />
        <el-button
          v-if="session.can('mandates.write') && session.user?.allAccounts"
          @click="dialog = 'template'"
          >权限模板</el-button
        >
        <el-button
          type="primary"
          :icon="Plus"
          v-if="session.can('mandates.write')"
          :disabled="!day"
          @click="dialog = 'proposal'"
          >申请交易权限</el-button
        >
      </div>
      <p v-if="error || !day" role="alert" class="negative">{{ error || '请选择完整日期' }}</p>
      <p v-else-if="!account" class="muted">
        选择账户查看指定交易日的有效授权。批量申请按账户独立复核。此处仅用于离线模拟。
      </p>
      <template v-else-if="data">
        <div class="summary">
          <strong>{{ account }} · {{ data.status }}</strong>
          <button v-if="data.current" class="link" @click="selected = data.current">
            {{ origin(data.current) }} · #{{ data.current.id }}　{{ validity(data.current) }}
          </button>
          <span v-else class="muted">当日无有效授权，按未授权处理</span>
        </div>
        <div v-if="data.current" class="toolbar">
          <span v-if="data.current.command" class="muted"
            >离线权限副本{{ data.current.receipt ? '已接收' : '待核对' }} · 非实盘授权</span
          >
          <el-button
            v-if="session.can('mandates.write')"
            type="danger"
            plain
            @click="beginRevoke(data.current)"
            >申请撤销授权</el-button
          >
        </div>
        <dl v-if="data.current">
          <div v-for="item in policySummary(data.current.policy)" :key="item.label">
            <dt>{{ item.label }}</dt>
            <dd>{{ item.after }}</dd>
          </div>
        </dl>
        <p v-if="data.status !== '正常'" class="warn">
          当前账户状态会限制已获批的权限，请通过试算核对具体操作。
        </p>
      </template>
    </section>
    <section class="panel">
      <div class="phead">
        <h2>申请与复核记录</h2>
        <div class="toolbar">
          <template v-if="focus"
            ><span>申请 #{{ focus }}</span
            ><button type="button" class="link" @click="resetFocus">清除定位</button></template
          >
          <select v-model="state" aria-label="审批状态">
            <option value="">全部状态</option>
            <option v-for="(text, k) in states" :key="k" :value="k">{{ text }}</option>
          </select>
          <button class="icon" aria-label="刷新权限记录" @click="refresh">
            <RefreshCw :size="16" />
          </button>
        </div>
      </div>
      <div class="scroll">
        <table aria-label="权限变更记录">
          <thead>
            <tr>
              <th>申请编号</th>
              <th>交易账户</th>
              <th>权限来源</th>
              <th>生效交易日</th>
              <th>截止交易日</th>
              <th>状态</th>
              <th>申请人</th>
              <th>申请时间（北京）</th>
              <th>复核人</th>
              <th>操作</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="entry in data?.items" :key="entry.id">
              <td>#{{ entry.id }}</td>
              <td>
                <button class="link" @click="account = entry.account">{{ entry.account }}</button>
              </td>
              <td>{{ origin(entry) }}</td>
              <td>{{ entry.from }}</td>
              <td>{{ entry.until || '长期' }}</td>
              <td>
                <span :class="entry.state">{{ states[entry.state] }}</span>
              </td>
              <td>{{ entry.applicant }}</td>
              <td>{{ when(entry.submittedAt) }}</td>
              <td>{{ entry.reviewer || '—' }}</td>
              <td>
                <button class="link" @click="selected = entry">
                  {{
                    entry.state === 'pending' &&
                    session.can('review') &&
                    entry.applicant !== session.user?.username
                      ? '复核'
                      : '详情'
                  }}
                </button>
              </td>
            </tr>
          </tbody>
        </table>
      </div>
      <div v-if="!data?.items.length" class="empty-state">
        {{ !day || error ? '查询不可用' : data ? '暂无匹配的权限申请' : '读取中…' }}
      </div>
      <div class="pager" v-if="data">
        <span>第 {{ page }} 页 · 本页 {{ data.items.length }} 条</span>
        <div class="toolbar">
          <el-button size="small" :disabled="page === 1" @click="page--">上一页</el-button
          ><el-button size="small" :disabled="!data.more" @click="page++">下一页</el-button>
        </div>
      </div>
    </section>
    <Proposal
      v-if="dialog === 'template' || dialog === 'proposal'"
      :edit-template="dialog === 'template'"
      :day="day"
      :account="account"
      :source="data?.current || null"
      @close="close"
    />
    <TradingBook v-if="dialog === 'book'" :account="account" :day="day" @close="close(false)" />
    <TraderDevices v-if="dialog === 'devices'" :account="account" @close="close(false)" />
    <FamilyAdmission
      v-if="dialog === 'family'"
      :key="account + day"
      :account="account"
      :day="day"
      @close="close(false)"
    />
    <Trial v-if="dialog === 'trial'" :account="account" :day="day" @close="close(false)" />
    <Decision v-if="selected" :entry="selected" @close="close" />

    <BusinessRows page="mandates" :day="day" />
  </div>
</template>
<style scoped>
.scope {
  padding: var(--pad);
}
.scope .el-select {
  width: min(260px, 100%);
}
input,
select {
  padding: 4px 8px;
  border-radius: 6px;
  height: 32px;
  min-width: 0;
  color: var(--ink);
  font: inherit;
  background: white;
  border: 1px solid var(--line);
}
label {
  display: flex;
  align-items: center;
  gap: 8px;
  color: var(--text);
  font-size: 13px;
}
.summary {
  margin-top: 16px;
  padding-top: 14px;
  border-top: 1px solid var(--line);
  display: flex;
  flex-wrap: wrap;
  gap: 8px 16px;
}
.summary button {
  white-space: normal;
  text-align: left;
}
h2 {
  font-weight: 600;
  font-size: 15px;
}
p {
  margin: 12px 0 0;
  font-size: 13px;
  line-height: 1.65;
}
dl {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 12px;
  margin: 14px 0 2px;
}
dt {
  color: var(--muted);
  font-size: 12px;
}
dd {
  margin: 4px 0 0;
  color: var(--ink);
  font-size: 13px;
  overflow-wrap: anywhere;
}
table {
  width: 100%;
  border-collapse: collapse;
  text-align: left;
  font: inherit;
  font-size: 13px;
  font-variant-numeric: tabular-nums;
  white-space: nowrap;
}
th,
td {
  padding: 0 12px;
  height: 37px;
  border-block: 1px solid var(--line);
  background: white;
}
th {
  font-weight: 500;
  color: var(--text);
  background: var(--soft);
}
th:first-child,
td:first-child {
  padding-left: var(--pad);
}
th:last-child,
td:last-child {
  position: sticky;
  right: 0;
  box-shadow: -1px 0 var(--line);
  text-align: center;
}
tbody tr:hover td {
  background: var(--hi);
}
.empty-state {
  padding: 44px var(--pad);
  text-align: center;
  color: var(--muted);
}
.pending {
  color: var(--warn);
}
.rejected {
  color: var(--down);
}
.approved {
  color: var(--up);
}
@media (max-width: 690px) {
  .scope .el-select {
    width: 100%;
  }
  .grow {
    display: none;
  }
  .scope .toolbar {
    gap: 8px;
  }
  .scope .el-button {
    padding: 8px 10px;
  }
  .phead {
    padding-block: 10px;
  }
  dl {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
}
</style>
