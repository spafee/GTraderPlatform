<script setup lang="ts">
import { computed } from 'vue'
import { marketTime } from './marketTime'
import type { Current } from './revision'
import TariffPanel from './TariffPanel.vue'
import DailyStatement from './DailyStatement.vue'
import { completeStatement, decimalLabel, matchesTariffs } from './ledger'
import { allowed, display, labels, points, states, type Access, type Action, type Run } from './schedule'
const props = defineProps<{ run: Run; access: Access; latest?: Current; hold: string }>()
defineEmits<{ action: [action: Action] }>()
const actions = computed(() =>
  ([...points, 'approve', 'resolve'] as Action[]).filter((action) =>
    allowed(props.run, action, props.access),
  ),
)
const snapshot = computed(() => {
  const { run } = props
  return matchesTariffs(run.binding, run.day, run.rates, run.next) ? run.rates : undefined
})
const notice = computed(() => {
  const { run, access } = props
  if (points.some((key) => run.steps[key] === 'frozen'))
    return '冻结步骤仅可查证，其他步骤仍按前置条件执行。'
  if (!run.binding) return '仅保存时点，尚未绑定账户与合约。请申请绑定已审批费率的计划。'
  if (!snapshot.value) return '缺少匹配的已审批费率快照，请核对当日及下一交易日的基础资料。'
  if (run.steps.settle === 'done' && (!run.evidence || !completeStatement(run.statement)))
    return '缺少结算依据，请先核对批次。'
  if (access.holdSettlement || props.latest?.revision) return ''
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
const local = computed(() => marketTime(props.run.zone))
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
    <template v-if="snapshot">
      <div class="facts rates">
        <span v-if="run.activeVersion && run.ownerAt"
          >回执时间 <b>{{ local(run.ownerAt) }}</b></span
        >
        <span
          >{{ latest?.revision ? '原结算费率版本' : '结算费率版本' }}
          <b>{{ snapshot.current.version }}</b></span
        >
        <span
          >交易端回执版本 <b>{{ run.activeVersion || '待确认' }}</b></span
        >
        <span
          >交易端风险可用（预留最高费）
          <b>{{ decimalLabel(run.available) }} {{ snapshot.current.currency }}</b></span
        >
      </div>
      <p v-if="latest?.revision" class="facts">
        第 {{ latest.revision }} 次更正 · 结算价 {{ decimalLabel(latest.mark) }} · 更正后费率版本
        {{ latest.rateVersion }}
      </p>
      <details v-if="latest?.revision && run.statement">
        <summary>原计划费率和原结算单 V1 · 已被更正</summary>
        <TariffPanel :rates="snapshot" />
        <DailyStatement
          original
          version="1"
          :statement="run.statement"
          :currency="snapshot.current.currency"
          :day="run.day"
          :published="false"
        />
      </details>
      <TariffPanel v-else :rates="snapshot" />
      <DailyStatement
        v-if="latest"
        :statement="latest.statement"
        :day="run.day"
        :published="latest.published"
        :version="latest?.version"
        :currency="snapshot.current.currency"
      />
      <router-link v-if="run.statement" class="link" to="/rollover?schedule=1&revisions=1"
        >查看结算版本与更正</router-link
      >
    </template>
    <details v-if="run.evidence" class="muted">
      <summary>原始结算依据</summary>
      {{ run.evidence }}
    </details>
    <p v-if="run.detail">{{ run.detail }}</p>
    <p v-if="hold" class="warn">{{ hold }}</p>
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
.rates {
  padding-top: 10px;
  border-top: 1px solid var(--line);
}
.rates b {
  font-variant-numeric: tabular-nums;
}
summary {
  cursor: pointer;
}
.toolbar .el-button {
  margin: 0;
}
</style>
