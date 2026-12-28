<script setup lang="ts">
import { shallowRef } from 'vue'
import { ElMessage } from 'element-plus'
import { api, ApiError, errorText } from '../api'
import { useRead } from '../useRead'
import { timestamp } from '../format'
import { summary, type Plan, type Query, type Kind } from './model'

const props = defineProps<{ kinds: Kind[]; query?: Query }>()
const emit = defineEmits<{ close: []; apply: [query: Query] }>()
const { data, error, refresh } = useRead<{ items: Plan[] }>(shallowRef('/api/reports/plans'))
const name = shallowRef('')
const removing = shallowRef<Plan>()
const pending = shallowRef(false),
  unknown = shallowRef(false)
const message = shallowRef('')
async function save() {
  if (pending.value || unknown.value) return
  name.value = name.value.trim()
  if (!removing.value && !name.value) {
    message.value = '请填写方案名称'
    return
  }
  pending.value = true
  message.value = ''
  try {
    if (removing.value) {
      const plan = removing.value
      const result = await api<{ id: string }>('/api/reports/plans/' + encodeURIComponent(plan.id), {
        method: 'DELETE',
        headers: { 'Content-Type': 'application/json' },
      })
      if (result.id !== plan.id) throw new Error('请核对方案删除结果')
      removing.value = undefined
      ElMessage.success('方案已删除')
    } else if (props.query) {
      const result = await api<Plan>('/api/reports/plans', {
        method: 'POST',
        body: JSON.stringify({ name: name.value, query: props.query }),
      })
      if (!result.id || result.name !== name.value) throw new Error('请核对方案保存结果')
      name.value = ''
      ElMessage.success('查询方案已保存')
    }
    refresh()
  } catch (e) {
    // A field validation rejection can be corrected here. A lost reply cannot be resubmitted safely.
    unknown.value = !(e instanceof ApiError && [400, 409].includes(e.status))
    message.value = errorText(e) + (unknown.value ? '。请重新打开查询方案核对记录。' : '')
  } finally {
    pending.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    append-to-body
    title="我的查询方案"
    width="min(830px,96vw)"
    :show-close="!pending"
    :close-on-click-modal="false"
    :close-on-press-escape="!pending"
    @close="emit('close')"
  >
    <template v-if="removing">
      <p class="negative">确认删除方案“{{ removing.name }}”？删除后不可恢复。</p>
      <p class="hint">{{ summary(removing.query, kinds) }}</p>
    </template>
    <template v-else>
      <p v-if="query" class="hint">当前条件　{{ summary(query, kinds) }}</p>
      <form v-if="query" class="bar" @submit.prevent="save">
        <input
          class="entry name"
          v-model="name"
          :disabled="pending || unknown"
          maxlength="40"
          required
          aria-label="方案名称"
          placeholder="为当前条件命名"
          autocomplete="off"
        />
        <el-button native-type="submit" type="primary" :loading="pending" :disabled="unknown"
          >保存方案</el-button
        >
      </form>
      <p class="hint">仅本人可见。应用方案会按当前权限和最新数据重新查询。</p>
      <div class="scroll">
        <table aria-label="查询方案">
          <thead>
            <tr>
              <th>方案名称</th>
              <th>操作</th>
              <th>查询范围</th>
              <th>创建时间（北京）</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="plan in data?.items" :key="plan.id">
              <td class="code">{{ plan.name }}</td>
              <td>
                <button class="link" :disabled="pending" @click="emit('apply', plan.query)">应用</button>
                <button class="link" :disabled="pending || unknown" @click="removing = plan">
                  删除
                </button>
              </td>
              <td class="wrap">{{ summary(plan.query, kinds) }}</td>
              <td>{{ timestamp(plan.createdAt) }}</td>
            </tr>
          </tbody>
        </table>
      </div>
      <div v-if="error" class="empty negative" role="alert">
        {{ error }} <button class="link" @click="refresh">重试</button>
      </div>
      <p v-else-if="!data || !data.items.length" class="empty">
        {{ data ? '还没有保存的查询方案' : '正在读取…' }}
      </p>
    </template>
    <p v-if="message" role="alert" class="negative">{{ message }}</p>
    <template #footer>
      <el-button :disabled="pending" @click="emit('close')">关闭</el-button>
      <template v-if="removing && !unknown">
        <el-button :disabled="pending" @click="removing = undefined">取消</el-button>
        <el-button type="danger" :loading="pending" @click="save">确认删除</el-button>
      </template>
    </template>
  </el-dialog>
</template>
<style scoped>
@import './report.css';
.name {
  width: 240px;
  max-width: 100%;
}
form,
.hint {
  margin: 0 0 12px;
}
</style>
