<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import { portfolioEndpoint, validLedger, streamID, type Portfolio } from './portfolio'
import { CalendarPlus, RefreshCw } from '@lucide/vue'
import { useRead } from '../useRead'
import { useSession } from '../session'
import { matchesTariffs } from './ledger'
import {
  canReview,
  queueSummary,
  queueHint,
  display,
  labels,
  points,
  runStatus,
  scopes,
  versionStates,
  type Dialog,
  type Snapshot,
} from './schedule'
import ScheduleDialog from './ScheduleDialog.vue'
import ScheduleRun from './ScheduleRun.vue'
import RevisionBoard from './RevisionBoard.vue'
import { revisionEndpoint, validBook, type RevisionBook } from './revision'

const props = defineProps<{ initialMarket: string; revisions: boolean }>()
const session = useSession()
const route = useRoute()
const router = useRouter()
const task = typeof route.query.task === 'string' ? route.query.task : ''
const targetId = typeof route.query.targetId === 'string' ? route.query.targetId : ''
const desk = typeof route.query.desk === 'string' ? route.query.desk : ''
const stream = computed(() =>
  streamID(desk) ? desk : typeof route.query.stream === 'string' ? route.query.stream : '',
)
const market = shallowRef(stream.value || desk || props.initialMarket)
watch(stream, (next, prior) => {
  if (next) market.value = next
  else if (market.value === prior) market.value = props.initialMarket
})
const context = useRead<Portfolio>(
  computed(() =>
    streamID(stream.value)
      ? portfolioEndpoint + '?' + new URLSearchParams({ stream: stream.value })
      : '',
  ),
  true,
)
const ledger = computed(() => {
  const rows = context.data.value?.items
  if (rows?.length === 1 && validLedger(rows[0]) && rows[0].stream === market.value) return rows[0]
})
const url = computed(() => '/api/market-schedule?' + new URLSearchParams({ market: market.value }))
const { data, error, refresh } = useRead<Snapshot>(url, true)
const dialog = shallowRef<Dialog>()
const chosen = shallowRef(task === 'posting' ? targetId : '')
const page = shallowRef(1)
watch(market, () => {
  if (stream.value && stream.value !== market.value)
    void router.replace({ query: { ...route.query, stream: undefined, day: undefined } })
  dialog.value = undefined
  chosen.value = ''
  correctionDay.value = ''
  page.value = 1
})
const options = shallowRef<Snapshot['markets']>([])
watch(data, (snapshot) => {
  if (snapshot?.market === market.value && snapshot.markets?.length) options.value = snapshot.markets
})
const selected = computed(() => data.value?.markets?.find((m) => m.market === market.value))
const valid = computed(() => {
  const v = data.value
  return (
    !!v &&
    !!selected.value &&
    (!stream.value || !!ledger.value) &&
    (!ledger.value ||
      [...v.versions, ...v.runs].every(
        (entry) =>
          !entry.binding ||
          (entry.binding.account === ledger.value?.account &&
            entry.binding.contract === ledger.value?.contract),
      )) &&
    v.market === market.value &&
    [...(v.versions ?? []), ...(v.runs ?? [])].every((e) => e.market === market.value)
  )
})
const versions = computed(() => data.value?.versions ?? [])
const runs = computed(() => data.value?.runs ?? [])
const existingBinding = computed(
  () => runs.value.find((run) => run.binding && run.steps.cutoff !== 'waiting')?.binding,
)
const oldest = computed(() =>
  runs.value.find(
    (r) =>
      r.day === data.value?.backlog?.oldest && r.steps.cutoff === 'done' && r.steps.publish !== 'done',
  ),
)
const current = computed(() => runs.value.find((run) => run.id === chosen.value) ?? runs.value[0])
const cursors = shallowRef<string[]>([])
const correctionDay = shallowRef('')
const before = computed(() => cursors.value.at(-1) ?? '')
const historyURL = computed(() =>
  valid.value
    ? revisionEndpoint +
      '?' +
      new URLSearchParams({ market: market.value, ...(before.value ? { before: before.value } : {}) })
    : '',
)
const history = useRead<RevisionBook>(historyURL, true)
const book = computed(() => {
  const result = history.data.value
  if (!validBook(result, market.value)) return
  if (
    ledger.value &&
    result.current.some(
      (c) =>
        c.account !== ledger.value?.account ||
        c.contract !== ledger.value?.contract ||
        c.currency !== ledger.value?.currency,
    )
  )
    return
  return result
})
const bookError = computed(
  () =>
    history.error.value ||
    (history.data.value && !book.value ? '结算版本与当前市场不一致，已暂停相关操作。' : ''),
)
const currentBill = computed(() =>
  book.value?.current.find(
    (c) =>
      c.day === current.value?.day &&
      c.account === current.value?.binding?.account &&
      c.contract === current.value?.binding?.contract &&
      c.currency === current.value?.rates?.current.currency,
  ),
)
watch([market, () => props.revisions], () => {
  if (!props.revisions) correctionDay.value = ''
  cursors.value = []
  dialog.value = undefined
})
function pageHistory(cursor: string) {
  cursors.value = cursor ? [...cursors.value, cursor] : cursors.value.slice(0, -1)
}
const access = computed(() => ({
  holdSettlement: !book.value || book.value.busy || (!!current.value?.statement && !currentBill.value),
  username: session.user?.username ?? '',
  execute: session.can('settlement.write') && session.can('platform.run'),
  review: session.can('review'),
  connected: !!data.value?.connected,
}))
const plan = computed(
  () =>
    versions.value.find((v) => v.scope === 'daily' && v.state === 'active') ??
    versions.value.find((v) => v.scope === 'special' && v.state === 'active' && v.enabled),
)
function close(changed: boolean) {
  if (dialog.value?.kind === 'run') chosen.value = dialog.value.item.id
  dialog.value = undefined
  if (changed) page.value = 1
  // Invalidate commands until the submission outcome has been re-read.
  data.value = undefined
  cursors.value = []
  history.data.value = undefined
  refresh()
}
const approvalTarget = computed(() => {
  if (!task) return true
  if (!valid.value || market.value !== desk || !targetId) return false
  if (task === 'posting')
    return !props.revisions && runs.value.some((x) => x.id === targetId && x.day === route.query.day)
  if (task === 'schedule')
    return !props.revisions && versions.value.some((x) => x.id === targetId && x.day === route.query.day)
  return (
    task === 'revision' &&
    props.revisions &&
    book.value?.items.some((x) => x.id === targetId && x.day === route.query.day)
  )
})
const approvalVersion = computed(() => versions.value.find((x) => x.id === targetId))
function reload() {
  if (!dialog.value) {
    refresh()
    history.refresh()
    context.refresh()
  }
}
defineExpose({ reload })
</script>
<template>
  <div class="stack schedules">
    <section class="panel">
      <div class="phead">
        <div class="toolbar">
          <label for="schedule-market">调度市场</label>
          <select id="schedule-market" v-model="market" :disabled="!!task">
            <option v-if="!options.some((m) => m.market === market)" :value="market">
              {{ market }}
            </option>
            <option
              v-for="m in options.filter((o) => !streamID(o.market) || o.market === stream)"
              :key="m.market"
              :value="m.market"
            >
              {{ m.market }}
            </option>
          </select>
          <el-button aria-label="刷新调度" :icon="RefreshCw" @click="reload" />
          <template v-if="valid && data && selected">
            <b v-if="ledger"
              >{{ ledger.market }} · {{ ledger.account }} · {{ ledger.product }} /
              {{ ledger.contract }}</b
            >
            <span>{{ selected.zone }}</span>
            <span :class="data.connected ? 'positive' : 'warn'">{{
              data.connected ? '独立模拟已接通' : '未连接模拟接口'
            }}</span>
          </template>
        </div>
        <el-button
          v-if="access.execute && !revisions"
          type="primary"
          :icon="CalendarPlus"
          :disabled="!valid"
          @click="dialog = { kind: 'new' }"
          >申请计划</el-button
        >
      </div>
      <p
        v-if="ledger && (ledger.state === 'verifying' || ledger.state === 'frozen')"
        class="note warn"
        role="status"
      >
        {{
          ledger.state === 'frozen' ? '账簿存在冻结步骤' : '上场查证中'
        }}。当前展示原有版本，请以对应执行登记的确认回执为准。
      </p>
      <template v-if="valid && selected && data && revisions">
        <p class="note">按已核验的历史成交逐日重算。更正需独立复核和主管上场，不回退当前交易日。</p>
      </template>
      <template v-else-if="valid && selected && data">
        <div class="basis">
          <span
            >日历参考 <b>{{ selected.day || '不可用' }}</b> →
            <b>{{ selected.next || '不可用' }}</b></span
          >
          <span v-if="plan"
            >最新{{ scopes[plan.scope] }}计划 #{{ plan.id }} · {{ plan.day
            }}{{ plan.scope === 'daily' ? ' 起' : '' }} · {{ plan.enabled ? '启用' : '停用' }}</span
          >
          <span v-else>暂无已批准的启用计划</span>
        </div>
        <dl v-if="plan?.enabled" class="summary">
          <div v-for="key in points" :key="key">
            <dt>{{ labels[key] }}</dt>
            <dd>{{ display(plan.plan[key]) }}</dd>
          </div>
        </dl>
        <p v-if="plan?.enabled" class="note binding" :class="{ warn: !plan.binding }">
          <template v-if="plan.binding"
            >计划绑定　{{ plan.binding.account }} · {{ plan.binding.contract }}　
            <span v-if="matchesTariffs(plan.binding, plan.day, plan.rates, plan.next)"
              >已审批费率版本 {{ plan.rates.current.version }}</span
            >
            <span v-else class="warn">缺少已审批的费率快照</span>
          </template>
          <template v-else>仅保存时点。需绑定账户、合约和已审批费率才可执行。</template>
        </p>
        <p v-if="data.warning" class="note warn" role="status">{{ data.warning }}</p>
        <p class="note" :class="{ warn: !data.connected }">
          {{
            data.connected
              ? '离线模拟。已启动批次沿用原计划，交易端实际版本见批次回执。'
              : '当前仅可维护计划，暂无模拟执行连接。'
          }}
        </p>
      </template>
      <p v-else class="empty" role="status">
        {{
          error ||
          context.error.value ||
          (stream && !context.data.value
            ? '正在核对组合账簿…'
            : data
              ? '市场数据不一致，已停止操作。请刷新核对。'
              : '正在读取调度计划…')
        }}
      </p>
    </section>
    <div v-if="task" class="panel toolbar">
      <span>审批定位 · {{ desk }} · {{ route.query.day }} · #{{ targetId }}</span>
      <button
        v-if="approvalTarget && task === 'schedule' && approvalVersion"
        class="link"
        @click="dialog = { kind: 'version', item: approvalVersion }"
      >
        查看指定计划
      </button>
      <router-link class="link" to="/approvals">返回审批中心</router-link>
    </div>
    <p v-if="!approvalTarget" role="status" class="panel empty">
      尚未匹配指定审批记录，请核对市场、日期和编号。
    </p>
    <template v-else-if="valid && data && selected && revisions">
      <RevisionBoard
        v-if="book"
        :key="market"
        :book="
          task === 'revision' ? { ...book, items: book.items.filter((i) => i.id === targetId) } : book
        "
        :zone="selected.zone"
        :runs="runs"
        :initial-day="
          correctionDay ||
          (typeof route.query.day === 'string' ? route.query.day : ledger ? undefined : current?.day)
        "
        :physical-market="ledger?.market"
        @select="correctionDay = $event"
        :before="before"
        @page="pageHistory"
        @refresh="close(true)"
      />
      <p v-else role="status" class="panel empty">{{ bookError || '正在读取结算版本…' }}</p>
    </template>
    <template v-else-if="valid && data && selected">
      <section v-if="task !== 'schedule'" class="panel">
        <div class="phead">
          <h2>执行批次<small>按市场当地时间显示</small></h2>
          <select
            v-if="current"
            aria-label="执行批次"
            :disabled="!!task"
            :value="current.id"
            @change="chosen = ($event.target as HTMLSelectElement).value"
          >
            <option v-for="run in runs" :key="run.id" :value="run.id">
              {{ run.day }} · 批次 #{{ run.id }} · 计划 #{{ run.version }} · {{ runStatus(run) }}
            </option>
          </select>
        </div>
        <p
          v-if="data.backlog?.count"
          class="note"
          :class="{ warn: data.backlog.count >= data.backlog.limit }"
          role="status"
          aria-label="待上场积压"
        >
          {{ queueSummary(data.backlog) }} · 最早 {{ data.backlog.oldest }}
          {{ oldest ? queueHint(oldest, book?.busy) : '请刷新核对批次。' }}
          <button
            v-if="oldest && !task && oldest.id !== current?.id"
            type="button"
            class="link"
            @click="chosen = oldest.id"
          >
            定位最早批次
          </button>
        </p>
        <ScheduleRun
          v-if="current"
          :key="current.id"
          :run="current"
          :latest="currentBill"
          :hold="
            bookError ||
            (book?.busy
              ? '更正待处理，原结算和上场暂缓。截止和日切仍按原计划执行。'
              : !book
                ? '正在核对结算版本…'
                : current?.statement && !currentBill
                  ? '无法确认当前结算版本，已暂停原结算及上场。'
                  : '')
          "
          :access="access"
          @action="dialog = { kind: 'run', item: current, action: $event }"
        />
        <p v-else class="empty">暂无执行批次</p>
      </section>
      <section v-if="!task" class="panel">
        <div class="phead">
          <h2>
            计划版本<small>{{ market }} · {{ versions.length }} 条</small>
          </h2>
          <span class="muted">指定日优先，取消例外后按每日计划执行。</span>
        </div>
        <div class="scroll" tabindex="0">
          <table aria-label="计划版本">
            <thead>
              <tr>
                <th>版本</th>
                <th>适用日期</th>
                <th>账户 / 合约</th>
                <th>状态</th>
                <th v-for="key in points" :key="key">{{ labels[key] }}</th>
                <th>申请人</th>
                <th>复核人</th>
                <th>操作</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="item in versions.slice((page - 1) * 10, page * 10)" :key="item.id">
                <td class="code">#{{ item.id }}</td>
                <td>
                  {{ scopes[item.scope] }} · {{ item.day }}{{ item.scope === 'daily' ? ' 起' : '' }}
                </td>
                <td>
                  {{
                    item.binding
                      ? item.binding.account + ' / ' + item.binding.contract
                      : item.enabled
                        ? '仅时点'
                        : '—'
                  }}
                </td>
                <td :class="{ warn: item.state === 'pending', negative: item.state === 'rejected' }">
                  {{ versionStates[item.state] }} ·
                  {{ item.enabled ? '启用' : item.scope === 'daily' ? '停用' : '取消例外' }}
                </td>
                <td v-for="key in points" :key="key">
                  {{ item.enabled ? display(item.plan[key]) : '—' }}
                </td>
                <td>{{ item.proposer }}</td>
                <td>{{ item.reviewer || '—' }}</td>
                <td>
                  <button class="link" @click="dialog = { kind: 'version', item }">
                    {{ access.review && canReview(item, access.username) ? '复核' : '详情' }}
                  </button>
                </td>
              </tr>
            </tbody>
          </table>
        </div>
        <p v-if="!versions.length" class="empty">暂无计划版本</p>
        <div v-if="versions.length > 10" class="pager">
          <el-pagination
            v-model:current-page="page"
            :total="versions.length"
            :page-size="10"
            layout="prev,pager,next"
            :pager-count="5"
            size="small"
          />
        </div>
      </section>
      <ScheduleDialog
        v-if="dialog"
        :dialog="dialog"
        :market="selected"
        :existing-binding="existingBinding"
        :ledger="ledger"
        :versions="versions"
        :access="access"
        @close="close"
      />
    </template>
  </div>
</template>
<style scoped>
@import '../operations/table.css';
.schedules {
  font-size: 13px;
  color: var(--text);
  overflow-wrap: anywhere;
}
.phead {
  padding-block: 10px;
}
select {
  max-width: 100%;
  min-height: 33px;
  border: 1px solid #d9e1ec;
  border-radius: 7px;
  padding: 0 9px;
  color: var(--ink);
  background: var(--paper);
}
.basis,
.summary {
  display: flex;
  gap: 6px 20px;
  padding: 8px var(--pad);
  flex-wrap: wrap;
}
.basis {
  background: var(--soft);
}
.summary {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  margin: 8px 0;
}
.summary dd {
  margin: 3px 0 0;
  font-size: clamp(16px, 1.35vw, 22px);
  color: var(--ink);
  font-weight: 600;
}
.summary div:last-child dd {
  color: var(--accent);
}
.note {
  padding: 0 var(--pad) 12px;
  color: var(--muted);
  font-size: 12px;
}
.binding {
  color: var(--text);
}
.basis + .note {
  padding-top: 10px;
}
.scroll :is(td, th):last-child {
  position: sticky;
  right: 0;
  background: var(--paper);
  box-shadow: -1px 0 var(--line);
}
.scroll th:last-child {
  background: var(--soft);
}
@media (max-width: 720px) {
  .summary {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
}
</style>
