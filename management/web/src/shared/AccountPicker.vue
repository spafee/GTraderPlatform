<script setup lang="ts">
import AccountPickerControl from '../accounts/AccountPicker.vue'
const selected = defineModel<string>({ required: true })
defineProps<{ label: string; runtime?: boolean }>()
</script>
<template>
  <AccountPickerControl
    :model-value="selected"
    :label="label"
    :runtime="runtime"
    @update:model-value="
      (id) => {
        if (typeof id === 'string') selected = id
      }
    "
  />
</template>
