<script setup lang="ts">
import { computed, ref } from 'vue'
import { ElMessage } from 'element-plus'
import { api, ApiError, errorText } from '../api'
import type { PortfolioView, Sort } from '../types'
import { columnLabels, filtersLabel, standard, type ViewSettings, type SavedView } from './tableView'
const props = defineProps<{
  page: PortfolioView
  runtime: boolean
  current: ViewSettings
  saved: SavedView
  path: string
}>()
const emit = defineEmits<{ applied: [value: SavedView]; restore: []; close: []; retry: [] }>()
const draft = ref({ ...props.current, columns: [...props.current.columns] })
const labels = computed(() => columnLabels(props.runtime))
const busy = ref(false),
  error = ref(''),
  conflict = ref(false)
function toggle(key: Sort) {
  const cols = draft.value.columns
  if (cols.includes(key)) draft.value.columns = cols.filter((c) => c !== key)
  else cols.push(key)
}
function move(i: number, step: number) {
  const cols = draft.value.columns
  const other = i + step
  if (i < 2 || other < 2 || other >= cols.length) return
  cols.splice(other, 0, ...cols.splice(i, 1))
}
function restore() {
  emit('restore')
  emit('close')
}
function retry() {
  emit('close')
  emit('retry')
}
async function submit(reset: boolean) {
  if (busy.value) return
  busy.value = true
  error.value = ''
  try {
    const reply = await api<SavedView>(props.path, {
      method: 'PUT',
      body: JSON.stringify({
        version: props.saved.version,
        ...(reset ? { reset: true } : { settings: draft.value }),
      }),
    })
    emit('applied', reply)
    emit('close')
    ElMessage.success(reset ? '已清除个人设置，保留本次查询' : '表格设置已保存')
  } catch (e) {
    error.value = errorText(e)
    conflict.value = e instanceof ApiError && e.status === 409
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    title="表格设置"
    width="min(520px,96vw)"
    :close-on-click-modal="false"
    :show-close="!busy"
    :close-on-press-escape="!busy"
    @close="emit('close')"
  >
    <p class="muted">
      {{ runtime ? '已核账交易明细' : '内部账户资金' }} ·
      仅保存到我的账号。重新打开时自动恢复列、排序和每页条数，筛选需手动载入。
    </p>
    <div v-if="saved.settings" class="saved">
      <span>已保存 · {{ filtersLabel(saved.settings, page) }}</span
      ><button class="link" :disabled="busy" @click="restore">载入已存视图</button>
    </div>
    <fieldset :disabled="busy">
      <legend>显示列</legend>
      <div class="settings-cols">
        <label v-for="(label, key) in labels" :key="key">
          <input
            type="checkbox"
            :checked="draft.columns.includes(key)"
            :disabled="key === 'name' || key === 'id' || key === draft.sort"
            @change="toggle(key)"
          />{{ label }}
        </label>
      </div>
      <div class="order" aria-label="可调整列顺序">
        <span v-for="(key, i) in draft.columns.slice(2)" :key="key">
          <button :aria-label="'左移' + labels[key]" :disabled="i === 0" @click="move(i + 2, -1)">
            ←
          </button>
          {{ labels[key] }}
          <button
            :aria-label="'右移' + labels[key]"
            :disabled="i === draft.columns.length - 3"
            @click="move(i + 2, 1)"
          >
            →
          </button>
        </span>
      </div>
      <p class="muted">名称、编号固定在前两列。要隐藏排序列，请先更换排序字段。导出仍包含完整字段。</p>
      <div class="sort-controls">
        <label
          >排序字段<select v-model="draft.sort">
            <option v-for="key in draft.columns" :key="key" :value="key">{{ labels[key] }}</option>
          </select></label
        >
        <label
          >方向<select v-model="draft.dir">
            <option value="asc">升序</option>
            <option value="desc">降序</option>
          </select></label
        >
        <label
          >每页<select v-model.number="draft.size">
            <option v-for="n in [10, 20, 50]" :key="n" :value="n">{{ n }} 条</option>
          </select></label
        >
      </div>
      <p>随设置保存的筛选 · {{ filtersLabel(draft, page) }}</p>
      <button class="link" @click="Object.assign(draft, standard(page))">使用默认列和排序</button>
    </fieldset>
    <p v-if="error" role="alert" class="negative">
      {{ error }} <button v-if="conflict" class="link" @click="retry">重新读取</button>
    </p>
    <template #footer
      ><div class="actions">
        <button v-if="saved.settings" class="link" :disabled="busy || conflict" @click="submit(true)">
          清除已存设置</button
        ><span class="grow"></span><el-button :disabled="busy" @click="emit('close')">取消</el-button
        ><el-button type="primary" :loading="busy" :disabled="conflict" @click="submit(false)"
          >保存并应用</el-button
        >
      </div></template
    >
  </el-dialog>
</template>
<style scoped>
fieldset {
  border: 0;
  margin: 14px 0;
  padding: 0;
  min-width: 0;
}
legend {
  font-weight: 600;
}
.saved,
.sort-controls,
.actions,
.order {
  display: flex;
  align-items: center;
  gap: 8px;
  flex-wrap: wrap;
}
.saved {
  justify-content: space-between;
  background: var(--soft);
  padding: 9px;
  overflow-wrap: anywhere;
}
.settings-cols {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(112px, 1fr));
  gap: 10px;
  margin: 10px 0 16px;
}
.settings-cols label {
  display: flex;
  gap: 4px;
  align-items: center;
}
.order span,
select {
  border: 1px solid var(--line);
  border-radius: 5px;
  padding: 3px;
}
.order button {
  background: none;
  border: 0;
  color: var(--accent);
  padding: 4px 6px;
}
.order button:disabled {
  opacity: 0.35;
}
.sort-controls label {
  display: grid;
  gap: 5px;
  flex: 1;
}
select {
  padding: 6px;
  color: inherit;
  background: transparent;
}
</style>
