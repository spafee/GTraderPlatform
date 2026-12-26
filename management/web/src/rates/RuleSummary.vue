<script setup lang="ts">
import { title, conditions, price, tierPeriods, usesAmounts, canDiscount, type Rule } from './model'
defineProps<{ rule: Rule }>()
</script>
<template>
  <div class="summary">
    <div class="rhead">{{ title(rule) }}　{{ price(rule) }}</div>
    <p>{{ rule.start }} 至 {{ rule.end || '长期' }}　{{ conditions(rule) }}</p>
    <p v-if="rule.kind === 'fee' && (canDiscount(rule) || usesAmounts(rule))">
      <span v-if="usesAmounts(rule)">最低 {{ rule.minimum }} {{ rule.currency }}　</span>
      <span v-if="canDiscount(rule)">公司减免 {{ rule.discount }}% · 返还 {{ rule.rebate }}%</span>
    </p>
    <p v-if="rule.tiers?.length">阶梯 · {{ tierPeriods[rule.tierBasis || 'fill'] }}</p>
    <p v-for="t in rule.tiers" :key="t.lots">
      满 {{ t.lots }} 手　{{ t.percent }}% + {{ t.fixed }} {{ rule.currency }}/手
    </p>
  </div>
</template>
