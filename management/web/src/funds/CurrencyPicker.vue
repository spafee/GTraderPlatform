<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { useRead } from '../useRead'
import type { Currency, Page } from './model'
defineProps<{ id: string }>()
const currency = defineModel<string>({ required: true })
const emit = defineEmits<{ rule: [value: Currency | undefined] }>()
const query = shallowRef('')
const options = useRead<Page<Currency>>(
  computed(() => '/api/funds/currencies?size=50&q=' + encodeURIComponent(query.value.trim())),
)
const selected = useRead<Page<Currency>>(
  computed(() =>
    currency.value ? '/api/funds/currencies?q=' + encodeURIComponent(currency.value) : '',
  ),
)
const rule = computed(() => selected.data.value?.items.find((c) => c.code === currency.value))
watch(rule, (next) => emit('rule', next), { immediate: true })
</script>
<template>
  <el-select
    :id="id"
    v-model="currency"
    filterable
    remote
    :remote-method="(q: string) => (query = q)"
    :loading="!options.data.value && !options.error.value"
    placeholder="搜索币种代码或名称"
    :no-data-text="options.error.value || '没有可用币种规则'"
  >
    <el-option
      v-for="item in options.data.value?.items"
      :key="item.code"
      :value="item.code"
      :label="item.code + ' · ' + item.name"
    />
  </el-select>
  <small v-if="currency && selected.data.value && !rule" class="negative">币种规则不可用</small>
  <small v-else-if="selected.error.value" class="negative"
    >{{ selected.error.value }}
    <button type="button" class="link" @click="selected.refresh">重试</button></small
  >
</template>
