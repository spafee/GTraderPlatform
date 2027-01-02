<script setup lang="ts">
import { shallowRef } from 'vue'
import { api, ApiError, errorText } from '../api'
import { useSession } from '../session'
import RequestFacts from './RequestFacts.vue'
import { fundStage, mayReview, type FundRequest } from './model'

const props = defineProps<{ item: FundRequest }>()
const emit = defineEmits<{ close: [refresh: boolean]; saved: [row: FundRequest] }>()
const session = useSession()
const own = props.item.applicant === session.user?.username
const stage = fundStage(props.item)
const canReview = mayReview(props.item, session.user?.username, session.can)
const note = shallowRef('')
const decision = shallowRef<'approve' | 'reject'>()
const pending = shallowRef(false)
const error = shallowRef('')
const blocked = shallowRef(false)

function choose(value: 'approve' | 'reject') {
  if (!canReview || pending.value || blocked.value) return
  note.value = note.value.trim()
  if (!note.value) {
    error.value = '请填写复核意见'
    return
  }
  error.value = ''
  decision.value = value
}

async function save() {
  if (!canReview || !decision.value || pending.value || blocked.value) return
  pending.value = true
  try {
    const row = await api<FundRequest>('/api/funds/requests/' + props.item.id + '/review', {
      method: 'POST',
      body: JSON.stringify({ stage, decision: decision.value, reason: note.value }),
    })
    if (row.id !== props.item.id) throw new Error('复核回执与申请编号不匹配')
    emit('saved', row)
  } catch (e) {
    error.value = errorText(e)
    blocked.value = true
  } finally {
    pending.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    append-to-body
    :title="canReview ? '资金复核' : '申请详情'"
    width="min(530px,94vw)"
    :show-close="!pending"
    :close-on-press-escape="!pending"
    :close-on-click-modal="false"
    @close="emit('close', blocked)"
  >
    <RequestFacts :item="item" />
    <p v-if="own && item.state === 'pending'" class="warn">本人申请需其他有权限的操作员复核。</p>
    <p v-else-if="item.state === 'pending' && stage === 'final' && !canReview" class="warn">
      终审须由另一名有资金终审权限的操作员办理。
    </p>
    <template v-if="canReview">
      <template v-if="decision">
        <p>复核意见　{{ note }}</p>
        <p class="warn">
          {{
            decision === 'approve'
              ? stage === 'first'
                ? '初审通过后转交终审，当前冻结保持不变。'
                : '批准后将按申请内容过账。'
              : '驳回后将释放该笔申请的冻结资金。'
          }}
        </p>
      </template>
      <label v-else
        >复核意见<input
          v-model="note"
          name="reviewNote"
          autocomplete="off"
          maxlength="200"
          placeholder="填写核对结果"
      /></label>
    </template>
    <p v-if="error" role="alert" class="negative">
      {{ error }}{{ blocked ? '。请关闭后核对最新状态。' : '' }}
    </p>
    <template #footer>
      <el-button :disabled="pending" @click="emit('close', blocked)">{{
        blocked ? '关闭并刷新' : '关闭'
      }}</el-button>
      <template v-if="canReview && !blocked">
        <template v-if="decision">
          <el-button :disabled="pending" @click="decision = undefined">返回</el-button>
          <el-button
            :loading="pending"
            :type="decision === 'approve' ? 'primary' : 'danger'"
            @click="save"
            >{{
              decision === 'approve'
                ? stage === 'first'
                  ? '确认初审通过'
                  : stage === 'final'
                    ? '确认终审过账'
                    : '确认批准'
                : '确认驳回'
            }}</el-button
          >
        </template>
        <template v-else>
          <el-button type="danger" plain @click="choose('reject')">驳回</el-button>
          <el-button type="primary" @click="choose('approve')">{{
            stage === 'first' ? '初审通过' : stage === 'final' ? '终审通过' : '批准'
          }}</el-button>
        </template>
      </template>
    </template>
  </el-dialog>
</template>
<style scoped>
label {
  display: grid;
  gap: 8px;
}
input {
  border: 1px solid #cbd5e5;
  border-radius: 6px;
  color: var(--ink);
  padding: 8px;
  width: 100%;
}
p {
  overflow-wrap: anywhere;
  line-height: 1.6;
  margin-top: 8px;
}
</style>
