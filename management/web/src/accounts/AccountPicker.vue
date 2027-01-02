<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { useRead } from '../useRead'
import type { Account, Portfolio } from '../types'
import AccountTree from './AccountTree.vue'
import { ElMessage } from 'element-plus'
defineOptions({ inheritAttrs: false })
const props = defineProps<{
  id?: string
  label?: string
  runtime?: boolean
  level?: '主账户'
  purpose?: '资金账户'
  group?: string
  exclude?: string
  multiple?: boolean
  placeholder?: string
}>()
const value = defineModel<string | string[]>({ required: true })
const emit = defineEmits<{ selected: [account?: Account] }>()
const query = shallowRef('')
const path = computed(() => {
  const term = query.value.trim()
  if (props.label)
    return (
      (props.runtime ? '/api/run/accounts?q=' : '/api/accounts?days=0&size=50&sort=id&dir=asc&q=') +
      encodeURIComponent(term)
    )
  const params = new URLSearchParams({ days: '0', size: '20' })
  if (props.level) params.set('level', props.level)
  if (props.purpose) params.set('purpose', props.purpose)
  if (props.group) params.set('group', props.group)
  if (term) params.set(/^\d{6,18}$/.test(term) ? 'id' : 'q', term)
  return '/api/accounts?' + params
})
const { data, error, refresh } = useRead<Portfolio>(path)
const choices = computed(() =>
  props.label
    ? data.value?.items
    : data.value?.items.filter((a) => a.id !== props.exclude && a.status !== '已销户'),
)
function choose(next: string | string[]) {
  emit(
    'selected',
    choices.value?.find((a) => a.id === next),
  )
}
const picker = shallowRef<{ blur: () => void }>()
const tree = shallowRef(false)
const pending = shallowRef('')
function openTree() {
  picker.value?.blur()
  tree.value = true
}
function closeTree() {
  tree.value = false
  pending.value = ''
}
watch(
  () => [props.runtime, props.group, props.exclude, props.purpose, props.level, value.value],
  closeTree,
)
const selection = useRead<Portfolio>(
  computed(() =>
    pending.value
      ? '/api/accounts?days=0&id=' +
        pending.value +
        '&level=' +
        encodeURIComponent(props.level || '') +
        '&purpose=' +
        encodeURIComponent(props.purpose || '') +
        '&group=' +
        encodeURIComponent(props.group || '')
      : '',
  ),
)
function pick(id: string) {
  if (props.label) {
    value.value = id
    closeTree()
    return
  }
  if (props.multiple && Array.isArray(value.value)) {
    if (!value.value.includes(id)) {
      if (value.value.length >= 50) {
        ElMessage.warning('最多选择 50 个账户')
        return
      }
      value.value = [...value.value, id]
    }
    closeTree()
    return
  }
  pending.value = id
}
watch([selection.data, selection.error], ([result, problem]) => {
  if (!pending.value || (!result && !problem)) return
  const row = result?.items.find(
    (a) => a.id === pending.value && a.id !== props.exclude && a.status !== '已销户',
  )
  if (!row) {
    ElMessage.warning(problem || '账户已变化，请重新选择')
    pending.value = ''
    return
  }
  value.value = row.id
  emit('selected', row)
  closeTree()
})
</script>
<template>
  <el-select
    v-bind="$attrs"
    ref="picker"
    :aria-label="label"
    :id="id"
    v-model="value"
    :multiple="multiple"
    :multiple-limit="50"
    filterable
    remote
    clearable
    value-on-clear=""
    :reserve-keyword="false"
    :loading="!data && !error"
    :remote-method="(q: string) => (query = q)"
    :placeholder="label || placeholder || '输入完整编号或名称查找'"
    :no-data-text="error || '没有符合条件的账户'"
    @change="choose"
  >
    <el-option v-for="a in choices" :key="a.id" :value="a.id" :label="a.id + ' · ' + a.name" />
    <template #footer v-if="!runtime || (data && data.total > data.items.length)">
      <small v-if="data && data.total > data.items.length"
        >显示前 {{ data.items.length }} 户，请输入账户编号或名称缩小范围</small
      >
      <button v-if="!runtime" type="button" class="link" @mousedown.prevent @click="openTree">
        从主子账户树选择
      </button>
    </template>
  </el-select>
  <AccountTree
    v-if="tree && !runtime"
    :level="level"
    :group="group"
    :purpose="purpose"
    :exclude="exclude"
    :include-closed="!!label"
    @pick="pick"
    @close="closeTree"
  />
  <small v-if="error" class="negative" role="alert"
    >{{ error }} <button type="button" class="link" @click="refresh">重试</button></small
  >
</template>
