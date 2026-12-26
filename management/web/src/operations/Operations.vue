<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { catalogs, references, type Kind } from './schema'
import CatalogTable from './CatalogTable.vue'
import Settlement from './Settlement.vue'

const props = defineProps<{ page: string; admin: boolean }>()
const active = shallowRef<Kind>('exchange')
const kind = computed(() =>
  props.page === 'parameters' ? 'parameter' : props.page === 'calendar' ? 'calendar' : active.value,
)
</script>

<template>
  <Settlement v-if="page === 'settlement'" />
  <section v-else class="panel">
    <nav v-if="page === 'reference'" aria-label="基础数据分类" class="categories">
      <button
        v-for="entry in references"
        :key="entry"
        type="button"
        :aria-pressed="active === entry"
        @click="active = entry"
      >
        {{ catalogs[entry].title }}
      </button>
    </nav>
    <CatalogTable :key="kind" :kind="kind" :admin="admin" />
  </section>
</template>

<style scoped>
.categories {
  padding: 0 var(--pad);
  display: flex;
  gap: 22px;
  border-bottom: 1px solid var(--line);
}
.categories button {
  height: 48px;
  color: var(--text);
  background: transparent;
  border: 0;
  border-bottom: 2px solid transparent;
  white-space: nowrap;
  padding: 0 3px;
  font-size: 14px;
}
.categories button:hover,
.categories [aria-pressed='true'] {
  color: var(--accent);
  border-bottom-color: var(--accent);
  font-weight: 600;
}
@media (max-width: 560px) {
  .categories {
    gap: 10px;
    justify-content: space-between;
  }
}
</style>
