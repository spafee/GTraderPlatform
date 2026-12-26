<script setup lang="ts">
import { computed } from 'vue'
const value = defineModel<string>({ required: true })
const props = withDefaults(defineProps<{ precision?: number; rate?: boolean; signed?: boolean }>(), {
  precision: 2,
})
// Keep the user's decimal text through review and JSON serialization.
const pattern = computed(() => {
  const n = props.precision
  const fraction = n > 0 ? '(\\.[0-9]{1,' + n + '})?' : ''
  if (props.rate)
    return '((0|[1-9][0-9]?)' + fraction + '|100' + (n > 0 ? '(\\.0{1,' + n + '})?' : '') + ')'
  return (props.signed ? '-?' : '') + '(0|[1-9][0-9]*)' + fraction
})
</script>
<template>
  <input
    v-model="value"
    inputmode="decimal"
    autocomplete="off"
    :pattern="pattern"
    :title="(rate ? '0 到 100，' : '') + '最多 ' + precision + ' 位小数'"
    class="num"
  />
</template>
<style scoped>
input {
  border: 1px solid #cbd5e5;
  background: white;
  padding: 8px;
  border-radius: 6px;
  width: 100%;
  min-width: 0;
}
</style>
