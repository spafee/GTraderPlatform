<script setup lang="ts">
import DecimalField from '../shared/DecimalField.vue'
import { draftNote, rates, type Template } from './directory'
defineProps<{ draft: Pick<Template, keyof typeof rates> }>()
const emit = defineEmits<{ change: [key: keyof typeof rates, value: string] }>()
</script>
<template>
  <p class="muted explanation">{{ draftNote }}按金额百分比填写，最多 6 位小数。</p>
  <label v-for="(label, key) in rates" :key="key"
    >{{ label }}（%）<DecimalField
      :model-value="draft[key]"
      @update:model-value="emit('change', key, $event)"
      :name="key"
      required
      :precision="6"
      rate
  /></label>
</template>
<style scoped>
.explanation {
  grid-column: 1/-1;
  font-size: 13px;
}
label {
  display: grid;
  gap: 6px;
  min-width: 0;
}
</style>
