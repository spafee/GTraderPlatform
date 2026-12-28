<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { Download } from '@lucide/vue'
import { api, errorText } from '../api'
import { timestamp } from '../format'
import { useRead } from '../useRead'
import { useSession } from '../session'
import { downloadFile } from '../shared/download'
import {
  kinds,
  rangeName,
  states,
  validDetail,
  validSnapshot,
  sameRequest,
  type Batch,
  type Dialog,
  type Detail,
} from './trial'
import TrialSnapshot from './TrialSnapshot.vue'

const { context } = defineProps<{ context: Dialog }>()
const emit = defineEmits<{
  close: [refresh: boolean]
  saved: [batch: Batch]
  revise: [detail: Detail, kind: 'correction' | 'recalc']
}>()
const session = useSession()
const saved = context.mode === 'saved'
const input = context.mode === 'saved' ? context.batch : context.input
const compareId = context.mode === 'saved' ? context.compareId : ''
const baseId = compareId || input.baseId
const baseUrl = '/api/settlements/'
const active = useRead<Detail>(
  computed(() => (context.mode === 'saved' ? baseUrl + encodeURIComponent(context.batch.id) : '')),
)
const prior = useRead<Detail>(
  computed(() => (saved && baseId ? baseUrl + encodeURIComponent(baseId) : '')),
)
const detail = computed(() => active.data.value)
const batch = computed(() => detail.value?.batch)
const statement = computed(() =>
  context.mode === 'preview' ? context.preview.statement : detail.value?.statement,
)
const previous = computed(() => (context.mode === 'preview' ? context.origin : prior.data.value))
const loadError = computed(() => {
  if (active.error.value || prior.error.value) return active.error.value || prior.error.value
  if (
    context.mode === 'saved' &&
    detail.value &&
    (!validDetail(detail.value, context.batch.id, input) || !sameRequest(detail.value.batch, input))
  )
    return '返回的批次和选定记录不符'
  if (statement.value && !validSnapshot(statement.value, input)) return '试算来源或范围不符'
  if (
    baseId &&
    previous.value &&
    (!validDetail(previous.value, baseId, input) ||
      (!compareId && previous.value.batch.state !== 'approved'))
  )
    return '原批次或对比范围不符'
  return ''
})
const ready = computed(() => !!statement.value && (!baseId || !!previous.value) && !loadError.value)
const self = computed(() => batch.value?.applicant === session.user?.username)
const review = computed(
  () => !compareId && batch.value?.state === 'pending' && !self.value && session.can('review'),
)
const revise = computed(
  () => !compareId && batch.value?.state === 'approved' && session.can('settlement.write'),
)
const submit = context.mode === 'preview' && session.can('settlement.write')
const title = compareId ? '历史批次对比' : saved ? '试算单详情' : '试算预览'
const note = shallowRef('')
const pending = shallowRef(false)
const locked = shallowRef(false)
const message = shallowRef('')
const actions = { submit: '提交复核', approve: '批准', reject: '驳回' }
type Action = keyof typeof actions
const decision = shallowRef<Action>()
function permitted(action: Action) {
  return ready.value && !pending.value && !locked.value && (action === 'submit' ? submit : review.value)
}
function choose(action: Action) {
  if (!permitted(action)) return
  note.value = note.value.trim()
  if (!note.value) {
    message.value = submit ? '请填写试算原因' : '请填写复核意见'
    return
  }
  message.value = ''
  decision.value = action
}
async function confirm() {
  const action = decision.value
  if (!action || !permitted(action)) return
  const drafting = context.mode === 'preview'
  const path = drafting ? '/api/settlements' : baseUrl + encodeURIComponent(context.batch.id) + '/review'
  const body = drafting
    ? { ...input, reason: note.value, token: context.preview.token }
    : { decision: action, reason: note.value }
  pending.value = true
  try {
    const reply = await api<Batch>(path, { method: 'POST', body: JSON.stringify(body) })
    const state = action === 'submit' ? 'pending' : action === 'approve' ? 'approved' : 'rejected'
    if (
      !reply.id ||
      reply.frozen !== true ||
      !sameRequest(reply, input) ||
      reply.state !== state ||
      (!drafting && reply.id !== context.batch.id)
    )
      throw new Error('回执与当前批次不符')
    emit('saved', reply)
  } catch (e) {
    message.value = errorText(e) + '。请关闭并核对最新试算历史。'
    locked.value = true
  } finally {
    pending.value = false
  }
}
async function download() {
  if (!batch.value || pending.value || !session.can('settlement.export')) return
  pending.value = true
  message.value = ''
  try {
    await downloadFile(
      baseUrl + encodeURIComponent(batch.value.id) + '/export',
      'trial-' + input.day + '-' + batch.value.id + '.csv',
    )
  } catch (e) {
    message.value = errorText(e)
  } finally {
    pending.value = false
  }
}
</script>

<template>
  <el-dialog
    :model-value="true"
    :title="title"
    append-to-body
    width="min(1100px,96vw)"
    :show-close="!pending"
    :close-on-click-modal="false"
    :close-on-press-escape="!pending"
    @close="emit('close', locked)"
  >
    <div v-if="loadError" class="negative" role="alert">{{ loadError }}</div>
    <div v-else-if="!ready" role="status" class="loading">正在核对批次与快照…</div>
    <template v-else-if="statement">
      <div class="bar caption">
        <strong v-if="batch">#{{ batch.id }} · {{ states[batch.state] }}</strong>
        <strong>{{ input.day }} · {{ rangeName(input) }} · {{ kinds[input.kind] }}</strong>
        <span v-if="input.baseId">基于 #{{ input.baseId }}</span>
        <span v-if="input.kind === 'correction'">{{ input.contract }} 假设价 {{ input.price }}</span>
        <span class="grow" />
        <button
          v-if="batch && session.can('settlement.export')"
          class="link"
          :disabled="pending"
          @click="download"
        >
          <Download :size="15" />导出试算单
        </button>
      </div>
      <p class="hold">
        管理端局部样本 ·
        正式结算保持冻结。复核仅归档试算结果和差异，不入账、不切换交易日、不修改基础结算价。
      </p>
      <div v-if="batch" class="meta">
        <p>
          申请人 {{ batch.applicant }} · {{ timestamp(batch.submittedAt) }} 北京时间　{{ batch.reason }}
        </p>
        <p v-if="batch.reviewer">
          复核人 {{ batch.reviewer }} · {{ timestamp(batch.reviewedAt) }} 北京时间　{{
            batch.reviewNote
          }}
        </p>
        <p v-else-if="self" class="warn">本人申请需其他有权限的操作员复核。</p>
      </div>
      <TrialSnapshot
        :statement="statement"
        :previous="previous"
        :compare-first="!!compareId || input.kind !== 'trial'"
      />
      <template v-if="review || submit">
        <label v-if="!decision" class="prompt"
          >{{ submit ? '试算原因' : '复核意见' }}
          <input
            v-model="note"
            :aria-label="submit ? '试算原因' : '复核意见'"
            class="entry"
            maxlength="200"
            autocomplete="off"
            :placeholder="submit ? '填写试算目的及差异处理说明' : '填写核对结论及异常处理意见'"
          />
        </label>
        <div v-else class="confirm">
          <p>
            即将{{ actions[decision] }} · {{ input.day }} · {{ rangeName(input)
            }}{{ batch ? ' · #' + batch.id : '' }}
          </p>
          <p>{{ submit ? '试算原因' : '复核意见' }}　{{ note }}</p>
          <p>核查事项 {{ statement.summary.issues }} 项。正式结算仍冻结。</p>
        </div>
      </template>
    </template>
    <p v-if="message" class="negative" role="alert">{{ message }}</p>
    <template #footer>
      <div class="bar">
        <el-button :disabled="pending" @click="emit('close', locked)">{{
          locked ? '关闭并刷新' : '关闭'
        }}</el-button>
        <span class="grow" />
        <template v-if="ready && !locked">
          <template v-if="decision">
            <el-button :disabled="pending" @click="decision = undefined">返回</el-button>
            <el-button
              :type="decision === 'reject' ? 'danger' : 'primary'"
              :loading="pending"
              @click="confirm"
              >确认{{ actions[decision] }}</el-button
            >
          </template>
          <el-button v-else-if="submit" type="primary" :disabled="pending" @click="choose('submit')"
            >提交复核</el-button
          >
          <template v-else-if="review">
            <el-button type="danger" :disabled="pending" plain @click="choose('reject')">驳回</el-button>
            <el-button type="primary" :disabled="pending" @click="choose('approve')">批准</el-button>
          </template>
          <template v-else-if="revise && detail">
            <el-button
              :disabled="pending || !detail.statement.positions.length"
              @click="emit('revise', detail, 'correction')"
              >更正试算价</el-button
            >
            <el-button :disabled="pending" type="primary" @click="emit('revise', detail, 'recalc')"
              >发起重算</el-button
            >
          </template>
        </template>
      </div>
    </template>
  </el-dialog>
</template>
<style scoped>
@import './trial.css';
.caption {
  margin-bottom: 10px;
  color: var(--ink);
}
.meta,
.prompt,
.confirm,
[role='alert'] {
  margin-top: 14px;
  line-height: 1.6;
}
.meta {
  font-size: 13px;
  color: var(--text);
}
.confirm {
  background: var(--soft);
  padding: 12px;
  border-radius: 8px;
  color: var(--ink);
}
.bar .el-button {
  margin-left: 0;
}
</style>
