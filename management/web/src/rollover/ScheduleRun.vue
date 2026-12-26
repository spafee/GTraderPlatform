<script setup lang="ts">
import { computed } from 'vue'
import { allowed, display, labels, points, states, type Access, type Action, type Run } from './schedule'
const props = defineProps<{ run: Run; access: Access }>()
defineEmits<{ action: [action: Action] }>()
const actions = computed(() =>
  ([...points, 'approve', 'resolve'] as Action[]).filter((action) =>
    allowed(props.run, action, props.access),
  ),
)
const notice = computed(() => {
  const { run, access } = props
  if (points.some((key) => run.steps[key] === 'frozen'))
    return '冻结步骤仅可查证，其他步骤仍按前置条件执行。'
  if (run.steps.settle === 'done' && !run.evidence) return '缺少结算依据，请先核对批次。'
  if (run.steps.settle === 'done' && !run.reviewer) {
    if ([run.proposer, run.settler].includes(access.username))
      return '计划申请人及结算执行人不能复核本次结算。'
    return '等待独立复核结算后上场。'
  }
  if (
    run.reviewer === access.username &&
    run.steps.publish === 'waiting' &&
    run.plan.publish.mode === 'manual'
  )
    return '请由另一位操作员人工上场。'
  return ''
})
const formatter = computed(() => {
  try {
    return new Intl.DateTimeFormat('sv-SE', {
      timeZone: props.run.zone,
      year: 'numeric',
      month: '2-digit',
      day: '2-digit',
      hour: '2-digit',
      minute: '2-digit',
      second: '2-digit',
      timeZoneName: 'shortOffset',
    })
  } catch {
    return undefined
  }
})
function local(raw?: string) {
  if (!raw) return '—'
  const time = Date.parse(raw)
  return Number.isFinite(time) && formatter.value ? formatter.value.format(time) : raw
}
</script>
<template>
  <div class="scroll" tabindex="0">
    <table aria-label="批次时点">
      <thead>
        <tr>
          <th>时点</th>
          <th>批次计划</th>
          <th>状态</th>
          <th>到期时间</th>
          <th>实际完成</th>
        </tr>
      </thead>
      <tbody>
        <tr v-for="key in points" :key="key">
          <td class="code">{{ labels[key] }}</td>
          <td>{{ display(run.plan[key]) }}</td>
          <td :class="{ positive: run.steps[key] === 'done', negative: run.steps[key] === 'frozen' }">
            {{ states[run.steps[key]] || '未知' }}
          </td>
          <td :title="run.due?.[key]">{{ local(run.due?.[key]) }}</td>
          <td :title="run.at?.[key]">{{ local(run.at?.[key]) }}</td>
        </tr>
      </tbody>
    </table>
  </div>
  <div class="details">
    <div class="facts">
      <span
        >回执交易日 <b>{{ run.activeDay || '不可用' }}</b></span
      >
      <span
        >回执时成交笔数 <b>{{ run.fills || '不可用' }}</b></span
      >
      <span
        >截止代际 <b>{{ run.generation || '不可用' }}</b></span
      >
      <span>计划申请人 {{ run.proposer || '—' }}</span>
      <span>计划复核人 {{ run.planReviewer || '—' }}</span>
      <span>结算执行人 {{ run.settler || '—' }}</span>
      <span>结算复核人 {{ run.reviewer || '—' }}</span>
      <span v-if="run.at?.approve">复核时间 {{ local(run.at.approve) }}</span>
    </div>
    <p v-if="run.evidence" class="muted">结算依据　{{ run.evidence }}</p>
    <p v-if="run.detail">{{ run.detail }}</p>
    <p v-if="notice" class="warn">{{ notice }}</p>
    <div v-if="actions.length" class="toolbar">
      <el-button v-for="action in actions" :key="action" @click="$emit('action', action)"
        >{{ action === 'approve' || action === 'resolve' ? '' : '人工' }}{{ labels[action] }}</el-button
      >
    </div>
  </div>
</template>
<style scoped>
@import '../operations/table.css';
.scroll :is(th, td):first-child {
  position: sticky;
  left: 0;
  background: var(--paper);
  box-shadow: 1px 0 var(--line);
}
.scroll th:first-child {
  background: var(--soft);
}
.details {
  display: grid;
  gap: 8px;
  padding: 12px var(--pad);
}
.facts {
  display: flex;
  flex-wrap: wrap;
  gap: 6px 20px;
}
.toolbar .el-button {
  margin: 0;
}
</style>
