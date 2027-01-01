<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { ElMessage } from 'element-plus'
import { api, errorText } from '../api'
import { timestamp } from '../format'
import { useRead } from '../useRead'
import { catalogs, showField, type Kind, type RecordRow } from './schema'

type Version = { id: string; at: string; record: RecordRow }
const props = defineProps<{ kind: Kind; record: RecordRow }>()
const emit = defineEmits<{ saved: [] }>()
const catalog = computed(() => catalogs[props.kind])
const key = computed(() =>
  Object.fromEntries(catalog.value.keys.map((k) => [k, props.record.fields[k]])),
)
const visible = shallowRef(false)
const page = shallowRef(1)
const chosen = shallowRef<Version>()
const busy = shallowRef(false)
const failure = shallowRef('')
const reason = shallowRef('')
const url = computed(() =>
  visible.value
    ? '/api/ops/' +
      props.kind +
      '/versions?' +
      new URLSearchParams({ ...key.value, page: String(page.value), size: '10' })
    : '',
)
const { data, error, refresh } = useRead<{ items: Version[]; more: boolean }>(url)
const diff = computed(() =>
  catalog.value.fields.filter((f) => props.record.fields[f.id] !== chosen.value?.record.fields[f.id]),
)
const compatible = computed(() =>
  catalog.value.fields.every((f) => chosen.value?.record.fields[f.id] !== undefined),
)
watch(page, () => {
  chosen.value = undefined
  reason.value = ''
})
function open() {
  page.value = 1
  failure.value = ''
  chosen.value = undefined
  reason.value = ''
  visible.value = true
}
function close() {
  if (!busy.value) {
    visible.value = false
    if (failure.value) emit('saved')
  }
}
async function restore() {
  if (
    !chosen.value ||
    busy.value ||
    failure.value ||
    !compatible.value ||
    !diff.value.length ||
    !reason.value.trim()
  )
    return
  busy.value = true
  try {
    const saved = await api<RecordRow>('/api/ops/' + props.kind + '/rollback/' + chosen.value.id, {
      method: 'POST',
      body: JSON.stringify({
        fields: props.record.fields,
        version: props.record.version,
        reason: reason.value.trim(),
      }),
    })
    ElMessage.success(
      props.kind === 'price'
        ? '恢复的结算价已提交复核'
        : catalog.value.title + '已恢复 · 新版本 v' + saved.version,
    )
    visible.value = false
    emit('saved')
  } catch (e) {
    failure.value = errorText(e)
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <el-button link type="primary" @click="open">版本</el-button>
  <el-dialog
    v-if="visible"
    :model-value="visible"
    append-to-body
    :title="catalog.title + '版本记录'"
    width="min(630px,94vw)"
    :close-on-click-modal="false"
    :close-on-press-escape="!busy"
    :show-close="!busy"
    @close="close"
  >
    <p class="summary">{{ Object.values(key).join(' / ') }}　当前 v{{ record.version }}</p>
    <p v-if="error" role="alert">
      {{ error }} <button class="link" type="button" @click="refresh">重试</button>
    </p>
    <p v-else-if="!data" role="status">正在读取历史版本…</p>
    <p v-else-if="!data.items.length" class="muted">暂无可恢复的历史版本</p>
    <template v-else>
      <div class="history">
        <el-select
          :model-value="chosen?.id"
          placeholder="选择要恢复的历史版本"
          aria-label="历史版本"
          :disabled="busy || !!failure"
          @change="
            (id: string) => {
              chosen = data?.items.find((v) => v.id === id)
              reason = ''
            }
          "
        >
          <el-option
            v-for="v in data.items"
            :key="v.id"
            :value="v.id"
            :label="'v' + v.record.version + ' · ' + timestamp(v.at) + ' 前（北京）'"
          />
        </el-select>
        <template v-if="page > 1 || data.more">
          <el-button :disabled="busy || !!failure || page === 1" @click="page--">上一页</el-button>
          <el-button :disabled="busy || !!failure || !data.more" @click="page++">下一页</el-button>
        </template>
      </div>
      <template v-if="chosen">
        <p v-if="!compatible" class="warn">历史字段与现行资料不一致，无法直接恢复。</p>
        <p v-else-if="!diff.length" class="muted">与当前记录一致，无需恢复。</p>
        <template v-else>
          <table>
            <thead>
              <tr>
                <th>字段</th>
                <th>当前 v{{ record.version }}</th>
                <th>恢复为 v{{ chosen.record.version }} 的值</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="f in diff" :key="f.id">
                <td>{{ f.label }}</td>
                <td class="muted">{{ showField(f, record.fields) }}</td>
                <td>{{ showField(f, chosen.record.fields) }}</td>
              </tr>
            </tbody>
          </table>
          <p class="muted">恢复后生成 v{{ record.version + 1 }}，保留全部历史版本。</p>
          <el-input
            v-model="reason"
            maxlength="200"
            :disabled="busy || !!failure"
            aria-label="恢复原因"
            placeholder="填写恢复原因（必填）"
          />
        </template>
      </template>
    </template>
    <p v-if="failure" role="alert" class="negative">{{ failure }}</p>
    <template #footer>
      <div class="toolbar end">
        <el-button :disabled="busy" @click="close">{{ failure ? '关闭并刷新' : '取消' }}</el-button>
        <el-button
          type="primary"
          :disabled="!compatible || !diff.length || !reason.trim() || !!failure"
          :loading="busy"
          @click="restore"
          >确认恢复</el-button
        >
      </div>
    </template>
  </el-dialog>
</template>
<style scoped>
.history {
  display: flex;
  gap: 8px;
  align-items: center;
  flex-wrap: wrap;
  margin-bottom: 14px;
}
.history .el-select {
  flex: 1 1 220px;
}
p {
  margin: 10px 0;
  font-size: 13px;
  overflow-wrap: anywhere;
}
.summary {
  margin-top: 0;
  color: var(--ink);
  font-weight: 550;
}
table {
  border-collapse: collapse;
  width: 100%;
  table-layout: fixed;
  text-align: left;
  font-size: 13px;
}
th,
td {
  border-bottom: 1px solid var(--line);
  padding: 8px;
  overflow-wrap: anywhere;
}
th {
  background: var(--soft);
  font-weight: 500;
}
</style>
