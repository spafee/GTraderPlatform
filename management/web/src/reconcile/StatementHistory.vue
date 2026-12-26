<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { ElMessage } from 'element-plus'
import { api, errorText } from '../api'
import { timestamp } from '../format'
import { useSession } from '../session'
import { useRead } from '../useRead'
import { states, type Detail } from './model'
import StatementDiff from './StatementDiff.vue'
const props = defineProps<{ id: string }>()
const emit = defineEmits<{ close: [] }>()
const session = useSession()
const url = computed(() => '/api/reconcile/' + props.id)
const { data, error, refresh } = useRead<Detail>(url)
const canHandle = computed(
  () => session.can('funds.write') && ['open', 'tracked'].includes(data.value?.status.state ?? ''),
)
const independent = computed(
  () =>
    session.user?.username !== data.value?.status.actor &&
    session.user?.username !== data.value?.status.creator,
)
const canReview = computed(
  () => session.can('review') && data.value?.status.state === 'pending' && independent.value,
)
const reason = shallowRef(''),
  decision = shallowRef(''),
  busy = shallowRef(false),
  issue = shallowRef('')
async function submit() {
  if (!data.value || busy.value || issue.value || !reason.value.trim() || !decision.value) return
  busy.value = true
  const handle = decision.value === 'handle'
  try {
    await api(url.value + (handle ? '/handle' : '/review'), {
      method: 'POST',
      body: JSON.stringify({
        version: data.value.status.version,
        reason: reason.value.trim(),
        decision: handle ? undefined : decision.value,
      }),
    })
    ElMessage.success('已记录对账进度')
    emit('close')
  } catch (e) {
    issue.value = errorText(e)
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    width="min(850px,94vw)"
    :title="'资金对账 #' + id"
    :close-on-click-modal="false"
    :close-on-press-escape="!busy"
    :show-close="!busy"
    @close="emit('close')"
  >
    <div class="recon">
      <p v-if="error" role="alert">{{ error }} <button class="link" @click="refresh">重试</button></p>
      <p v-else-if="!data" role="status">正在读取对账快照…</p>
      <template v-else>
        <StatementDiff :snapshot="data.snapshot" />
        <h3 class="table-title">处理记录</h3>
        <p v-for="event in data.events" :key="event.version" class="sub">
          <span class="muted">{{ timestamp(event.at) }}（北京）</span>　{{ event.actor }} ·
          {{ states[event.state] }}　{{ event.reason }}
        </p>
        <p v-if="data.snapshot.issues" class="warn">
          复核仅确认处理说明，差异继续保留。更正资金须另走资金流程，再按新截止对账。
        </p>
        <p v-if="!independent && data.status.state === 'pending'" class="muted sub">
          须由录入人、提交人以外的操作员复核。
        </p>
        <template v-if="canHandle || canReview">
          <template v-if="!decision">
            <el-input
              v-model="reason"
              class="sub"
              maxlength="200"
              :aria-label="canHandle ? '处理说明' : '复核意见'"
              :placeholder="canHandle ? '填写处理措施、关联记录或跟踪说明' : '填写复核意见'"
            />
          </template>
          <div v-else class="block">
            <strong>{{
              decision === 'handle'
                ? '提交独立复核'
                : decision === 'return'
                  ? '退回重新处理'
                  : data.snapshot.issues
                    ? '复核处理说明并继续跟踪'
                    : '确认核平'
            }}</strong>
            <p>{{ reason }}</p>
          </div>
        </template>
        <p v-if="issue" class="negative" role="alert">{{ issue }}</p>
        <div class="bar action">
          <el-button :disabled="busy" @click="emit('close')">{{
            issue ? '关闭并刷新' : '关闭'
          }}</el-button>
          <template v-if="!issue">
            <template v-if="decision">
              <el-button :disabled="busy" @click="decision = ''">返回修改</el-button>
              <el-button :loading="busy" type="primary" @click="submit">确认提交</el-button>
            </template>
            <el-button
              v-else-if="canHandle"
              :disabled="!reason.trim()"
              type="primary"
              @click="decision = 'handle'"
              >提交复核</el-button
            >
            <template v-else-if="canReview">
              <el-button :disabled="!reason.trim()" @click="decision = 'return'">退回</el-button>
              <el-button :disabled="!reason.trim()" type="primary" @click="decision = 'confirm'">{{
                data.snapshot.issues ? '复核并跟踪' : '核平'
              }}</el-button>
            </template>
          </template>
        </div>
      </template>
    </div></el-dialog
  >
</template>
