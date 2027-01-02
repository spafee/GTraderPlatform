<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { ElMessage } from 'element-plus'
import { RefreshCw } from '@lucide/vue'
import { api, errorText } from '../api'
import { timestamp } from '../format'
import { useRead } from '../useRead'
import { downloadFile } from '../shared/download'
import { jobStates, summary, type Query, type Result, type Kind, type Job } from './model'

const props = defineProps<{
  kinds: Kind[]
  source?: { query: Query; result: Pick<Result, 'total' | 'revision' | 'note'> }
}>()
defineEmits<{ close: [] }>()
const creating = shallowRef(!!props.source)
const pending = shallowRef(false),
  blocked = shallowRef(false)
const message = shallowRef('')
const path = '/api/reports/jobs'
const { data, error, refresh } = useRead<{ items: Job[] }>(computed(() => (creating.value ? '' : path)))
const rows = shallowRef<Job[]>()
watch([data, error], ([value, failure], _, onCleanup) => {
  if (failure) {
    rows.value = undefined
    return
  }
  if (!value) return
  rows.value = value.items
  if (!value.items.some((job) => job.state === 'queued' || job.state === 'running')) return
  const timer = setInterval(() => {
    if (!document.hidden && !pending.value) refresh()
  }, 2000)
  onCleanup(() => clearInterval(timer))
})
async function create() {
  if (!props.source || blocked.value || pending.value) return
  const { query, result } = props.source
  pending.value = true
  try {
    const desk = query.kind === 'deskPerformance'
    const job = await api<Job>(desk ? '/api/mandates/trading-book/export' : path, {
      method: 'POST',
      body: JSON.stringify(
        desk
          ? {
              master: query.filters.master,
              currency: query.filters.currency,
              day: query.from,
              axis: query.groups[0],
              pin: result.revision,
            }
          : { query, revision: result.revision },
      ),
    })
    if (!job.id) throw new Error('请核对任务中心登记情况')
    ElMessage.success('已提交 Excel 任务 #' + job.id)
    creating.value = false
  } catch (e) {
    message.value = errorText(e) + '。请先核对任务中心，再重新查询报表。'
    blocked.value = true
  } finally {
    pending.value = false
  }
}
async function download(job: Job) {
  if (pending.value || job.state !== 'ready') return
  pending.value = true
  message.value = ''
  try {
    await downloadFile(
      path + '/' + encodeURIComponent(job.id) + '/download',
      '报表-' + job.query.kind + '-' + job.id + '.xlsx',
    )
  } catch (e) {
    message.value = errorText(e)
    refresh()
  } finally {
    pending.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    append-to-body
    :title="creating ? '导出 Excel' : '报表任务中心'"
    :width="creating ? 'min(520px,94vw)' : 'min(1050px,96vw)'"
    :show-close="!pending"
    :close-on-click-modal="false"
    :close-on-press-escape="!pending"
    @close="$emit('close')"
  >
    <template v-if="creating && source">
      <p class="hint">{{ summary(source.query, kinds) }}</p>
      <p class="hint">
        按当前版本生成全部 {{ source.result.total }} 行，包含所有分页。完成后可在本人任务中心下载。
      </p>
      <p class="hint muted">{{ source.result.note }}</p>
    </template>
    <template v-else>
      <div class="bar">
        <p class="hint">仅显示本人最近 30 项。排队和生成中的任务每 2 秒刷新，下载时重新核对权限。</p>
        <span class="grow" />
        <button class="icon" aria-label="刷新导出任务" @click="refresh"><RefreshCw :size="16" /></button>
      </div>
      <div class="scroll">
        <table aria-label="报表任务">
          <thead>
            <tr>
              <th>任务</th>
              <th>状态</th>
              <th>操作</th>
              <th>已生成行数</th>
              <th>查询范围</th>
              <th>提交时间（北京）</th>
              <th>完成时间（北京）</th>
              <th>过期时间（北京）</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="job in rows" :key="job.id">
              <td class="code">#{{ job.id }}</td>
              <td
                :class="{
                  positive: job.state === 'ready',
                  negative: job.state === 'failed',
                  warn: job.state === 'expired',
                }"
              >
                {{ jobStates[job.state] }}
              </td>
              <td>
                <button
                  v-if="job.state === 'ready'"
                  class="link"
                  :disabled="pending"
                  @click="download(job)"
                >
                  下载 Excel
                </button>
                <span v-else-if="job.state === 'failed' || job.state === 'expired'" class="muted"
                  >请重新查询</span
                >
                <span v-else>—</span>
              </td>
              <td class="numeric">{{ job.rows }}</td>
              <td class="wrap">
                {{ summary(job.query, kinds) }}
                <p v-if="job.error" class="negative">{{ job.error }}</p>
              </td>
              <td>{{ timestamp(job.createdAt) }}</td>
              <td>{{ job.finishedAt ? timestamp(job.finishedAt) : '—' }}</td>
              <td>{{ job.expiresAt ? timestamp(job.expiresAt) : '—' }}</td>
            </tr>
          </tbody>
        </table>
      </div>
      <div v-if="error" class="negative empty" role="alert">{{ error }}</div>
      <p v-else-if="!rows || !rows.length" class="empty">
        {{ rows ? '暂无导出任务' : '正在读取导出任务…' }}
      </p>
    </template>
    <p v-if="message" class="negative" role="alert">{{ message }}</p>
    <template #footer>
      <el-button :disabled="pending" @click="$emit('close')">关闭</el-button>
      <el-button v-if="creating && !blocked" :loading="pending" type="primary" @click="create"
        >确认生成</el-button
      >
      <el-button v-if="creating && blocked" @click="creating = false">查看任务中心</el-button>
    </template>
  </el-dialog>
</template>
<style scoped>
@import './report.css';
.hint {
  margin-bottom: 10px;
}
</style>
