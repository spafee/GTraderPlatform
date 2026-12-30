<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { useRead } from '../useRead'
import type { Portfolio } from '../types'
const selected = defineModel<string>({ required: true })
const props = defineProps<{ label: string; runtime?: boolean }>()
const query = shallowRef('')
const { data, error } = useRead<Portfolio>(
  computed(
    () =>
      (props.runtime ? '/api/run/accounts?q=' : '/api/accounts?days=0&size=50&sort=id&dir=asc&q=') +
      encodeURIComponent(query.value.trim()),
  ),
)
</script>
<template>
  <el-select
    v-model="selected"
    :aria-label="label"
    filterable
    clearable
    remote
    :value-on-clear="''"
    :placeholder="label"
    :remote-method="(v: string) => (query = v)"
    :loading="!data && !error"
    :no-data-text="error || '无匹配账户'"
  >
    <el-option v-for="a in data?.items" :key="a.id" :label="a.id + ' · ' + a.name" :value="a.id" />
    <template #footer v-if="data && data.total > data.items.length">
      <small>显示前 {{ data.items.length }} 户，请输入账户编号或名称缩小范围</small>
    </template>
  </el-select>
</template>
