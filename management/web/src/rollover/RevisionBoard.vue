<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { History } from '@lucide/vue'
import { useSession } from '../session'
import DailyStatement from './DailyStatement.vue'
import RevisionDialog from './RevisionDialog.vue'
import { decimalLabel } from './ledger'
import { marketTime } from './marketTime'
import {
  actionsFor,
  changeLabel,
  revisionScopes,
  revisionStates,
  type RevisionBook,
  type Revision,
  type Context,
} from './revision'
import type { Run } from './schedule'

const props = defineProps<{
  book: RevisionBook
  zone: string
  runs: Run[]
  before: string
  initialDay?: string
  physicalMarket?: string
}>()
const emit = defineEmits<{ refresh: []; page: [cursor: string]; select: [day: string] }>()
const session = useSession()
const rights = computed(() => ({
  user: session.user?.username ?? '',
  correct: session.can('settlement.correct'),
  review: session.can('review'),
  publish: session.can('settlement.republish') && session.can('platform.run'),
  connected: props.book.connected,
}))
const selected = shallowRef(
  props.physicalMarket && props.initialDay
    ? props.initialDay
    : (props.book.current.find((c) => c.day === props.initialDay)?.day ??
        props.book.current[0]?.day ??
        ''),
)
watch(selected, (value) => emit('select', value))
const bill = computed(() => props.book.current.find((c) => c.day === selected.value))
const inspect = shallowRef<Context>()
const page = shallowRef(1)
const local = computed(() => marketTime(props.zone))
const items = computed(() => props.book.items)
const visible = computed(() => items.value.slice((page.value - 1) * 10, page.value * 10))
watch(
  () => props.before,
  () => (page.value = 1),
)
watch(
  () => props.book.current,
  (rows) => {
    if (!selected.value && rows.length) selected.value = rows[0].day
  },
)
function actionName(item: Revision) {
  const next = actionsFor(item, rights.value, props.runs)[0]
  if (next === 'approve') return '复核'
  if (next === 'submit') return '提交'
  if (next === 'publish') return '上场'
  if (next === 'resolve') return '查证'
  if (next === 'cancel') return '查看 / 撤回'
  return '详情'
}
function close() {
  inspect.value = undefined
  emit('refresh')
}
</script>
<template>
  <section class="panel">
    <div class="phead">
      <h2>
        结算版本<small>{{ book.market }} · 最近 {{ book.current.length }} 个结算日</small>
      </h2>
      <div v-if="book.current.length" class="toolbar">
        <select v-model="selected" aria-label="更正起始结算日" class="entry">
          <option v-if="!bill" disabled :value="selected">请选择结算日</option>
          <option v-for="current in book.current" :key="current.day" :value="current.day">
            {{ current.day }} · V{{ current.version }} · {{ current.published ? '已上场' : '未上场' }}
          </option>
        </select>
        <el-button
          v-if="rights.correct"
          :icon="History"
          type="primary"
          :disabled="!bill || book.busy"
          @click="bill && (inspect = { current: bill })"
          >申请更正</el-button
        >
      </div>
    </div>
    <p v-if="book.busy" class="alert warn" role="status">
      更正正在办理，原结算和上场暂缓。交易及日切继续。
    </p>
    <div class="stack inset" v-if="bill">
      <div class="toolbar">
        <b>{{ bill.account }} · {{ bill.contract }} · {{ bill.currency }}</b>
        <span>结算价 {{ decimalLabel(bill.mark) }}</span>
        <span v-if="bill.adjustment && bill.adjustment !== '0'"
          >当日累计调仓 {{ changeLabel(bill.adjustment) }} 手</span
        >
        <span>费率版本 {{ bill.rateVersion }}</span>
        <span>{{ bill.revision ? '市场更正序号 ' + bill.revision : '原始结算' }}</span>
      </div>
      <DailyStatement
        :statement="bill.statement"
        :day="bill.day"
        :currency="bill.currency"
        :published="bill.published"
        :version="bill.version"
      />
    </div>
    <p v-else class="empty">{{ book.current.length ? '请选择结算日' : '本市场暂无已结算账单' }}</p>
  </section>
  <section class="panel">
    <div class="phead">
      <h2>更正记录<small>按市场当地时间显示</small></h2>
      <span class="muted">重算和复核均不会直接上场</span>
    </div>
    <div class="scroll" tabindex="0" v-if="visible.length">
      <table aria-label="结算更正记录">
        <thead>
          <tr>
            <th>编号</th>
            <th>追溯区间</th>
            <th>状态</th>
            <th>范围</th>
            <th>更正价</th>
            <th class="numeric">调仓（手）</th>
            <th>重选费率</th>
            <th>申请人</th>
            <th>复核人</th>
            <th>上场人</th>
            <th>上场安排</th>
            <th>创建时间</th>
            <th>操作</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="item in visible" :key="item.id">
            <td class="code">#{{ item.id }}</td>
            <td>
              {{ item.day
              }}<span v-if="item.through && item.through !== item.day"> 至 {{ item.through }}</span>
            </td>
            <td
              :class="{
                positive: item.state === 'applied',
                warn: ['pending', 'approved', 'queued'].includes(item.state),
                negative: ['failed', 'frozen', 'stale'].includes(item.state),
              }"
            >
              {{ revisionStates[item.state]
              }}<span v-if="item.revision"> · 序号 {{ item.revision }}</span>
            </td>
            <td>{{ revisionScopes[item.scope] }} · {{ item.target }}</td>
            <td class="numeric">{{ item.mark ? decimalLabel(item.mark) : '不变' }}</td>
            <td class="numeric">
              {{ item.adjustment && item.adjustment !== '0' ? changeLabel(item.adjustment) : '不变' }}
            </td>
            <td>{{ item.rates ? '是' : '否' }}</td>
            <td>{{ item.proposer }}</td>
            <td>{{ item.reviewer || '—' }}</td>
            <td>{{ item.operator || '—' }}</td>
            <td>
              {{
                item.mode === 'timed'
                  ? local(item.due)
                  : item.mode === 'manual' && item.operator
                    ? '人工'
                    : '—'
              }}
            </td>
            <td>{{ local(item.created) }}</td>
            <td>
              <button class="link" @click="inspect = { item }">{{ actionName(item) }}</button>
            </td>
          </tr>
        </tbody>
      </table>
    </div>
    <p v-else class="empty">暂无更正记录</p>
    <div class="pager" v-if="before || book.hasMore || items.length > 10">
      <button v-if="before" class="link" @click="emit('page', '')">较新记录</button>
      <el-pagination
        v-if="items.length > 10"
        v-model:current-page="page"
        :page-size="10"
        :total="items.length"
        :pager-count="5"
        size="small"
        layout="prev,pager,next"
      />
      <button v-if="book.hasMore && items.length" class="link" @click="emit('page', items.at(-1)!.id)">
        更早记录
      </button>
    </div>
  </section>
  <RevisionDialog
    v-if="inspect"
    :context="inspect"
    :physical-market="physicalMarket"
    :book="book"
    :zone="zone"
    :rights="rights"
    :runs="runs"
    @close="close"
  />
</template>
<style scoped>
@import '../operations/table.css';
.phead {
  padding-block: 10px;
}
.entry {
  border: 1px solid var(--el-border-color);
  border-radius: 7px;
  background: var(--paper);
  color: var(--ink);
  padding: 6px 8px;
  max-width: 100%;
}
.inset {
  padding: 0 var(--pad) 14px;
  gap: 10px;
}
.inset b {
  color: var(--ink);
}
.alert {
  padding: 8px var(--pad);
  background: var(--soft);
  margin-bottom: 10px;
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
@media (max-width: 520px) {
  .toolbar {
    gap: 6px;
  }
  .phead .toolbar {
    width: 100%;
  }
  .entry {
    min-width: 0;
    flex: 1;
  }
}
</style>
