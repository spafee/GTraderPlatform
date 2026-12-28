<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { ElMessage } from 'element-plus'
import { api, ApiError, errorText } from '../api'
import { useSession } from '../session'
import BookLine from './BookLine.vue'
import { dayTypes, states, inNewYork, type Dialog, type Overview, type Plan } from './model'
const props = defineProps<{ dialog: Dialog; data: Overview }>()
const emit = defineEmits<{ close: [changed: boolean] }>()
const item = props.dialog.mode === 'detail' ? props.dialog.item : undefined
const entry = props.dialog.mode === 'calendar' ? props.dialog.entry : undefined
// A refresh already in flight must not replace the evidence being confirmed.
const basis = item?.basis ?? props.data.basis
const snapshotKey = props.data.key
const session = useSession()
const canReview = computed(
  () => item?.state === 'pending' && session.can('review') && item.proposer !== session.user?.username,
)
const kind = shallowRef(entry?.kind ?? 'workday')
const mode = shallowRef('manual')
const date = shallowRef('')
const clock = shallowRef('')
const reason = shallowRef('')
const decision = shallowRef('')
const issue = shallowRef('')
const busy = shallowRef(false)
const blocked = shallowRef(false)
const valid = computed(
  () => !!reason.value.trim() && (mode.value !== 'auto' || !!(date.value && clock.value)),
)
const title = entry ? '维护独立市场日历' : item ? '切换记录 #' + item.id : '申请交易日切换'
const action = computed(() => {
  if (entry) return entry.day + ' · ' + dayTypes[kind.value]
  if (item)
    return decision.value === 'rejected'
      ? '驳回申请'
      : item.scheduledAt
        ? '通过并按计划自动执行'
        : '通过后立即切换'
  return mode.value === 'manual'
    ? '申请复核通过后立即切换'
    : '申请于纽约当地 ' + date.value + ' ' + clock.value + ' 自动切换'
})
function verify(value: string) {
  issue.value = ''
  if (valid.value) decision.value = value
}
async function save() {
  if (busy.value || !decision.value || blocked.value || !valid.value) return
  const payload = entry
    ? { ...entry, market: 'SIMX', kind: kind.value }
    : item
      ? { decision: decision.value }
      : {
          market: basis.market,
          key: snapshotKey,
          day: basis.day,
          next: basis.next,
          mode: mode.value,
          ...(mode.value === 'auto' ? { date: date.value, clock: clock.value } : {}),
        }
  const path = entry ? 'calendar' : item ? 'plans/' + item.id + '/review' : 'plans'
  busy.value = true
  try {
    const result = await api<{ state?: Plan['state'] }>('/api/rollover/' + path, {
      method: 'POST',
      body: JSON.stringify({ ...payload, reason: reason.value }),
    })
    if (result.state === 'frozen') ElMessage.warning('切换已冻结，请查看记录')
    else ElMessage.success(result.state ? states[result.state] : '日历已保存')
    emit('close', true)
  } catch (e) {
    issue.value = errorText(e)
    blocked.value = !(e instanceof ApiError && e.status === 400)
    if (!blocked.value) decision.value = ''
  } finally {
    busy.value = false
  }
}
</script>

<template>
  <el-dialog
    :model-value="true"
    :title="title"
    width="min(607px,94vw)"
    :show-close="!busy"
    :close-on-click-modal="false"
    :close-on-press-escape="!busy"
    @close="emit('close', false)"
  >
    <div class="form">
      <template v-if="entry">
        <p>
          <strong>SIMX · {{ entry.day }}</strong
          >　{{
            entry.version
              ? '原类型 ' + dayTypes[entry.kind] + ' · 版本 ' + entry.version
              : '按自然日连续新增'
          }}
        </p>
        <label v-if="!decision"
          >日历类型
          <select v-model="kind">
            <option v-for="(label, key) in dayTypes" :key="key" :value="key">{{ label }}</option>
          </select>
        </label>
        <p class="muted">特殊交易日按开市处理。此设置仅用于 SIMX 的独立离线演练。</p>
      </template>
      <template v-else>
        <p>
          <strong>SIMX　{{ basis.day }} → {{ basis.next }}</strong
          >　纽约市场
        </p>
        <BookLine
          v-if="basis.closing"
          :book="basis.closing"
          :title="item?.state === 'done' ? '独立开账快照' : '拟结转依据'"
        />
        <p v-if="basis.closing" class="muted">
          结算代际 {{ basis.closing.generation }} · 截止 {{ basis.closing.cutoff }} · 纽约
          {{ inNewYork(basis.closing.confirmedAt) }}
        </p>
        <template v-if="item">
          <p>申请人 {{ item.proposer }} · 纽约 {{ inNewYork(item.proposedAt) }}　{{ item.reason }}</p>
          <p>
            执行计划　{{
              item.scheduledAt
                ? '纽约 ' +
                  inNewYork(item.scheduledAt) +
                  ' / UTC ' +
                  new Date(item.scheduledAt).toISOString().slice(0, 19).replace('T', ' ')
                : '复核通过后立即执行'
            }}
          </p>
          <p v-if="item.reviewedAt">
            复核人 {{ item.reviewer }} · 纽约 {{ inNewYork(item.reviewedAt) }}　{{ item.decisionReason }}
          </p>
          <p v-if="item.executedAt">
            执行人 {{ item.executor }} · 纽约 {{ inNewYork(item.executedAt) }}
          </p>
          <p :class="{ hold: item.state === 'frozen' }">{{ states[item.state] }}　{{ item.outcome }}</p>
          <p v-if="item.state === 'pending' && item.proposer === session.user?.username" class="hold">
            不能复核本人的申请。
          </p>
          <p v-if="item.state === 'pending' && data.blocked" class="hold">
            {{ data.blocked }}。请先驳回并核对依据。
          </p>
        </template>
        <template v-else-if="!decision">
          <label
            >切换方式
            <select v-model="mode">
              <option value="manual">手动 · 复核通过后立即执行</option>
              <option value="auto">自动 · 复核后按计划执行</option>
            </select>
          </label>
          <div v-if="mode === 'auto'" class="schedule">
            <label>执行日期（纽约）<input v-model="date" type="date" :min="data.naturalDay" /></label>
            <label>执行时间（纽约）<input v-model="clock" type="time" /></label>
          </div>
          <p v-if="mode === 'auto'" class="muted">
            使用纽约当地自然时间。夏令时重复或跳过的时刻不予受理，到时重新核对回执及授权。
          </p>
        </template>
      </template>
      <template v-if="!item || canReview">
        <template v-if="!decision">
          <label
            >{{ entry ? '变更原因' : item ? '复核意见' : '申请原因' }}
            <input v-model.trim="reason" maxlength="200" />
          </label>
        </template>
        <template v-else>
          <p class="confirm">
            <strong>{{ action }}</strong><br />{{ reason }}
          </p>
          <p v-if="!entry" class="hold">仅处理 SIMX 独立开账。若核验不通过，切换将冻结。</p>
        </template>
      </template>
      <p v-if="issue" class="hold" role="alert">{{ issue }}</p>
      <div class="toolbar end">
        <el-button :disabled="busy" @click="emit('close', false)">关闭</el-button>
        <template v-if="!blocked">
          <template v-if="decision">
            <el-button :disabled="busy" @click="decision = ''">返回修改</el-button>
            <el-button type="primary" :loading="busy" @click="save">确认提交</el-button>
          </template>
          <template v-else-if="canReview">
            <el-button :disabled="!valid" @click="verify('rejected')">驳回</el-button>
            <el-button type="primary" :disabled="!valid || !!data.blocked" @click="verify('approved')">{{
              item?.scheduledAt ? '通过计划' : '通过并切换'
            }}</el-button>
          </template>
          <el-button v-else-if="!item" type="primary" :disabled="!valid" @click="verify('submit')">{{
            entry ? '核对日历' : '核对申请'
          }}</el-button>
        </template>
      </div>
    </div>
  </el-dialog>
</template>
<style scoped>
.form {
  display: grid;
  grid-template-columns: minmax(0, 1fr);
  gap: 12px;
  font-size: 13px;
  line-height: 1.6;
  overflow-wrap: anywhere;
}
.form label {
  display: grid;
  gap: 5px;
  min-width: 0;
}
.form input,
.form select {
  width: 100%;
  min-width: 0;
  height: 35px;
  border: 1px solid #d9e1ec;
  border-radius: 7px;
  padding: 0 9px;
  background: var(--paper);
  color: var(--ink);
}
.schedule {
  display: flex;
  flex-wrap: wrap;
  gap: 12px;
}
.schedule label {
  flex: 1 1 150px;
}
.hold {
  color: #925114;
}
.confirm {
  padding: 10px 12px;
  border-radius: 8px;
  background: var(--hi);
}
</style>
