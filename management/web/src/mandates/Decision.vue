<script setup lang="ts">
import { computed, ref } from 'vue'
import { ElMessage } from 'element-plus'
import { api, ApiError, errorText } from '../api'
import { useSession } from '../session'
import { origin, when, validity, states, policySummary, type Entry } from './model'
import ChangeSummary from '../shared/ChangeSummary.vue'
const props = defineProps<{ entry: Entry }>()
const emit = defineEmits<{ close: [refresh: boolean] }>()
const session = useSession()
const own = computed(() => session.user?.username === props.entry.applicant)
const eligible = computed(() => props.entry.state === 'pending' && session.can('review') && !own.value)
const rows = computed(() => [
  { label: '账户与档案版本', after: props.entry.account + ' · v' + props.entry.revision },
  { label: '生效区间', after: validity(props.entry) },
  { label: '权限来源', after: origin(props.entry) },
  ...(props.entry.revokes
    ? [
        {
          label: '撤销范围',
          after:
            '全部交易及资金授权，含此前已批准的未来授权。已设置下属范围的主账户撤权后，子账户也将暂停新委托',
        },
      ]
    : policySummary(props.entry.policy)),
  ...(props.entry.command
    ? [
        { label: '离线指令号', after: props.entry.command },
        { label: '离线权限副本回执', after: props.entry.receipt || '待确认，禁止重复办理' },
      ]
    : []),
  { label: '申请人', after: props.entry.applicant + ' · ' + when(props.entry.submittedAt) },
])
const note = ref('')
const pending = ref(false)
const error = ref('')
const blocked = ref(false)
const verdict = ref<boolean>()
async function decide() {
  if (!eligible.value || pending.value || blocked.value || !note.value.trim() || verdict.value == null)
    return
  pending.value = true
  try {
    await api('/api/mandates/' + props.entry.id + '/review', {
      method: 'POST',
      body: JSON.stringify({ approve: verdict.value, reason: note.value.trim() }),
    })
    ElMessage.success(verdict.value ? '已批准，请核对离线回执' : '已驳回')
    emit('close', true)
  } catch (e) {
    error.value = errorText(e)
    blocked.value = !(e instanceof ApiError) || e.status !== 400
  } finally {
    pending.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    :title="'权限申请 #' + entry.id + ' · ' + states[entry.state]"
    width="min(600px,94vw)"
    :show-close="!pending"
    :close-on-click-modal="false"
    :close-on-press-escape="!pending"
    @close="emit('close', blocked)"
  >
    <ChangeSummary :rows="rows" :reason="entry.reason" />
    <div v-if="entry.reviewedAt" class="detail">
      复核人 {{ entry.reviewer }} · {{ when(entry.reviewedAt) }}
      <p>{{ entry.reviewNote }}</p>
    </div>
    <div v-else-if="own" class="detail">需由其他有权限的操作员复核</div>
    <div v-else-if="eligible">
      <el-input
        v-if="verdict == null"
        v-model="note"
        aria-label="复核意见"
        maxlength="200"
        placeholder="填写复核意见（必填）"
      />
      <div v-else class="detail">
        {{ verdict ? '批准后按生效日期替代原有权限' : '驳回后保留原有权限' }}
        <p>{{ note }}</p>
      </div>
    </div>
    <p v-if="error" role="alert" class="negative">{{ error }}</p>
    <template #footer
      ><div class="toolbar end">
        <el-button :disabled="pending" @click="emit('close', blocked)">{{
          blocked ? '关闭并刷新' : '关闭'
        }}</el-button>
        <template v-if="eligible && !blocked">
          <template v-if="verdict == null">
            <el-button :disabled="!note.trim()" @click="verdict = false">驳回</el-button>
            <el-button :disabled="!note.trim()" type="primary" @click="verdict = true">批准</el-button>
          </template>
          <template v-else>
            <el-button :disabled="pending" @click="verdict = undefined">返回</el-button>
            <el-button type="primary" :loading="pending" @click="decide">{{
              verdict ? '确认批准' : '确认驳回'
            }}</el-button>
          </template>
        </template>
      </div></template
    >
  </el-dialog>
</template>
<style scoped>
.detail {
  padding: 12px;
  background: var(--soft);
  border-radius: 6px;
  overflow-wrap: anywhere;
}
p {
  margin: 8px 0 0;
}
</style>
