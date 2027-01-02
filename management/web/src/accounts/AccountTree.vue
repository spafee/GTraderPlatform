<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import AccountBranch from './AccountBranch.vue'
const props = defineProps<{
  level?: string
  purpose?: string
  group?: string
  exclude?: string
  includeClosed?: boolean
}>()
const emit = defineEmits<{ pick: [id: string]; close: [] }>()
const q = shallowRef(''),
  term = shallowRef('')
const filter = computed(() =>
  new URLSearchParams({
    level: props.level || '',
    purpose: props.purpose || '',
    group: props.group || '',
    exclude: props.exclude || '',
    includeClosed: String(!!props.includeClosed),
    q: term.value,
  }).toString(),
)
</script>
<template>
  <el-dialog
    append-to-body
    :model-value="true"
    title="主子账户树"
    width="min(500px,96vw)"
    @close="emit('close')"
  >
    <div class="tree-search">
      <el-input
        v-model="q"
        maxlength="80"
        placeholder="账户编号或名称"
        aria-label="搜索账户树"
        clearable
        @clear="term = ''"
        @keydown.enter.prevent.stop="term = q.trim()"
      />
      <button class="btn" type="button" @click="term = q.trim()">查找</button>
    </div>
    <div class="branches" :key="filter">
      <AccountBranch :filter="filter" @pick="emit('pick', $event)" />
    </div>
  </el-dialog>
</template>
<style scoped>
.tree-search {
  display: flex;
  gap: 8px;
  margin-bottom: 8px;
}
.branches {
  max-height: 54vh;
  overflow: auto;
}
</style>
