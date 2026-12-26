<script setup lang="ts">
defineProps<{ rows: { label: string; before?: string; after: string }[]; reason: string }>()
</script>
<template>
  <dl class="review">
    <template v-for="row in rows" :key="row.label">
      <dt>{{ row.label }}</dt>
      <dd>
        <del v-if="row.before != null && row.before !== row.after">{{ row.before || '未填写' }}</del>{{
          row.after || '未填写'
        }}
      </dd>
    </template>
    <dt>操作原因</dt>
    <dd>{{ reason }}</dd>
  </dl>
</template>
<style scoped>
.review {
  display: grid;
  grid-template-columns: auto minmax(0, 1fr);
  gap: 12px 14px;
  font-variant-numeric: tabular-nums;
  margin: 12px 0;
}
dt {
  color: var(--muted);
}
dd {
  text-align: right;
  margin: 0;
  color: var(--ink);
  overflow-wrap: anywhere;
  white-space: pre-line;
}
del {
  color: var(--muted);
  margin-right: 8px;
}
</style>
