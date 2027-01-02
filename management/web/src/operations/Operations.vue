<script setup lang="ts">
import BusinessRows from '../BusinessRows.vue'
import { computed, shallowRef, inject, watch } from 'vue'
import { routeLocationKey } from 'vue-router'
import { calendarKinds, catalogs, references, type Kind } from './schema'
import CatalogTable from './CatalogTable.vue'
import Settlement from './Settlement.vue'
import MarketClock from './MarketClock.vue'

const props = defineProps<{ page: string; admin: boolean; exportable?: boolean }>()
const reference = shallowRef<Kind>('exchange')
const route = inject(routeLocationKey, undefined)
const focus = computed(() =>
  props.page === 'reference' && typeof route?.query.priceReview === 'string'
    ? route.query.priceReview
    : '',
)
watch(
  [focus, () => (props.page === 'reference' ? route?.query.catalog : undefined)],
  ([id, requested]) => {
    reference.value = id ? 'price' : (references.find((entry) => entry === requested) ?? 'exchange')
  },
  { immediate: true },
)
const calendar = shallowRef<Kind>('calendar')
const revision = shallowRef(0)
const kind = computed(() =>
  props.page === 'parameters'
    ? 'parameter'
    : props.page === 'calendar'
      ? calendar.value
      : reference.value,
)
function select(entry: Kind) {
  if (props.page === 'calendar') calendar.value = entry
  else reference.value = entry
}
</script>

<template>
  <Settlement v-if="page === 'settlement'" />
  <template v-else>
    <MarketClock v-if="page === 'calendar'" :revision="revision" />
    <section class="panel">
      <nav
        v-if="page === 'reference' || page === 'calendar'"
        :aria-label="page === 'reference' ? '基础数据分类' : '交易日历分类'"
        class="categories"
      >
        <button
          v-for="entry in page === 'reference' ? references : calendarKinds"
          :key="entry"
          type="button"
          :aria-pressed="kind === entry"
          @click="select(entry)"
        >
          {{ catalogs[entry].title }}
        </button>
      </nav>
      <CatalogTable
        :key="kind"
        :kind="kind"
        :price-focus="focus"
        :admin="admin"
        :exportable="exportable"
        @changed="revision++"
      />
    </section>
  </template>

  <BusinessRows v-if="page !== 'settlement'" :page="page" :key="page" />
</template>

<style scoped>
.categories {
  padding: 0 var(--pad);
  display: flex;
  flex-wrap: wrap;
  gap: 0 18px;
  border-bottom: 1px solid var(--line);
}
.categories button {
  height: 46px;
  color: var(--text);
  border-bottom: 2px solid transparent;
  white-space: nowrap;
  padding: 0 2px;
  font-size: 14px;
}
.categories button:hover,
.categories [aria-pressed='true'] {
  color: var(--accent);
  border-bottom-color: var(--accent);
  font-weight: 600;
}
@media (max-width: 700px) {
  .categories {
    gap: 0 13px;
  }
  .categories button {
    font-size: 13px;
    height: 38px;
  }
}
</style>
