<script setup lang="ts">
import { decimalLabel, statementGroups, type DailyStatement } from './ledger'
defineProps<{
  statement: DailyStatement
  currency: string
  published: boolean
  day: string
  version?: string
  original?: boolean
}>()
</script>
<template>
  <section class="daily" :aria-label="original ? '原始结算单' : '每日结算单'">
    <div class="heading">
      <strong>{{ original ? '原始结算单' : '每日结算单' }} · {{ day }}</strong>
      <b v-if="version">V{{ version }}</b>
      <span v-if="original" class="muted">已被更正</span>
      <span v-else :class="published ? 'positive' : 'warn'">{{
        published ? '已确认上场' : '未确认上场'
      }}</span>
    </div>
    <div class="group" v-for="group in statementGroups" :key="group.title">
      <div class="group-name">
        {{ group.title }}<span>{{ 'unit' in group ? group.unit : currency }}</span>
      </div>
      <dl>
        <div v-for="(label, key) in group.fields" :key="key">
          <dt>{{ label }}</dt>
          <dd>{{ decimalLabel(statement[key as keyof DailyStatement]) }}</dd>
        </div>
      </dl>
    </div>
  </section>
</template>
<style scoped>
.daily {
  min-width: 0;
  border: 1px solid var(--line);
  border-radius: 8px;
  overflow: hidden;
  color: var(--text);
  font-size: 13px;
}
.heading {
  display: flex;
  flex-wrap: wrap;
  gap: 8px 18px;
  padding: 9px 12px;
  background: var(--soft);
}
strong,
dd {
  color: var(--ink);
}
.group {
  display: grid;
  grid-template-columns: 105px 1fr;
  gap: 4px 8px;
  padding: 9px 12px;
  border-top: 1px solid var(--line);
}
.group-name {
  font-weight: 500;
}
.group-name span {
  display: block;
  font-size: 12px;
  color: var(--muted);
}
dl {
  display: grid;
  grid-template-columns: repeat(5, minmax(0, 1fr));
  gap: 8px 12px;
  text-align: right;
  margin: 0;
  min-width: 0;
}
dt {
  font-size: 12px;
  color: var(--muted);
}
dd {
  margin: 3px 0 0;
  overflow-wrap: anywhere;
  font-variant-numeric: tabular-nums;
  font-weight: 600;
}
@container (max-width: 690px) {
  .group {
    display: block;
  }
  .group-name span {
    display: inline;
    margin-left: 8px;
  }
  dl {
    grid-template-columns: repeat(3, minmax(0, 1fr));
    margin-top: 5px;
  }
}
@container (max-width: 430px) {
  dl {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
}
.daily {
  container-type: inline-size;
}
</style>
