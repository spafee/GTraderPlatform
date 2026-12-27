<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { useRead } from '../useRead'
import { catalogs, lookupLabel, type Lookup, type Page } from './schema'

const props = defineProps<{ id: string; source?: Lookup }>()
const value = defineModel<string>({ required: true })
const pattern = shallowRef('')
const url = computed(() =>
  props.source ? '/api/ops/' + props.source + '?q=' + encodeURIComponent(pattern.value.trim()) : '',
)
const { data, error, refresh } = useRead<Page>(url)
const placeholder = computed(() =>
  props.source ? '检索' + catalogs[props.source].title + '代码或名称' : '请先选择映射类型',
)
</script>

<template>
  <el-select
    :id="'ops-' + id"
    v-model="value"
    :disabled="!source"
    filterable
    remote
    :remote-method="(q: string) => (pattern = q)"
    :placeholder="placeholder"
    :loading="!!source && !data && !error"
    :no-data-text="pattern ? '未找到匹配记录' : '请先维护上级资料'"
  >
    <el-option
      v-for="row in data?.items"
      :key="row.fields.code"
      :label="lookupLabel(row)"
      :value="row.fields.code"
    />
  </el-select>
  <div v-if="error" class="negative" role="alert">
    {{ error }} <el-button link type="primary" @click="refresh">重试</el-button>
  </div>
  <small v-else-if="value === 'UNKNOWN' && (source === 'region' || source === 'category')" class="warn"
    >待补充 · 尚未指定{{ catalogs[source].title }}</small
  >
  <small v-else-if="data && data.total > data.items.length" class="muted"
    >显示前 {{ data.items.length }} 条，输入完整代码可精确定位。</small
  >
</template>
