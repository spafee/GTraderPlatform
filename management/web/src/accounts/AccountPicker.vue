<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { useRead } from '../useRead'
import type { Account, Portfolio } from '../types'
const props = defineProps<{
  id: string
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
  const params = new URLSearchParams({ days: '0', size: '20' })
  if (props.level) params.set('level', props.level)
  if (props.purpose) params.set('purpose', props.purpose)
  if (props.group) params.set('group', props.group)
  if (term) params.set(/^\d{6,18}$/.test(term) ? 'id' : 'q', term)
  return '/api/accounts?' + params
})
const { data, error, refresh } = useRead<Portfolio>(path)
const choices = computed(() =>
  data.value?.items.filter((a) => a.id !== props.exclude && a.status !== '已销户'),
)
function choose(next: string | string[]) {
  emit(
    'selected',
    choices.value?.find((a) => a.id === next),
  )
}
</script>
<template>
  <el-select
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
    :placeholder="placeholder || '输入完整编号或名称查找'"
    no-data-text="没有符合条件的账户"
    @change="choose"
  >
    <el-option v-for="a in choices" :key="a.id" :value="a.id" :label="a.id + ' · ' + a.name" />
  </el-select>
  <small v-if="error" class="negative" role="alert"
    >{{ error }} <button type="button" class="link" @click="refresh">重试</button></small
  >
</template>
