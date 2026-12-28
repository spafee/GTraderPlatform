<script setup lang="ts">
import { allowed, choices, scopes, type Options, type Scope } from './trial'
import AccountPicker from '../shared/AccountPicker.vue'

defineProps<{ options: Options; history?: boolean }>()
const day = defineModel<string>('day', { required: true })
const scope = defineModel<Scope | ''>('scope', { required: true })
const target = defineModel<string>('target', { required: true })
</script>
<template>
  <label class="range"
    >{{ history ? '历史日期' : '交易日' }}
    <input
      type="date"
      v-model="day"
      class="entry"
      :aria-label="history ? '历史交易日' : '试算交易日'"
      :required="!history"
    />
  </label>
  <select
    v-model="scope"
    class="entry"
    :aria-label="history ? '历史范围' : '试算范围'"
    @change="target = ''"
  >
    <option v-if="history" value="">全部范围</option>
    <option v-for="key in allowed(options)" :key="key" :value="key">{{ scopes[key] }}</option>
  </select>
  <AccountPicker
    v-if="scope === 'account'"
    v-model="target"
    class="account-picker"
    :label="history ? '历史账户' : '选择试算账户'"
  />
  <select
    v-else-if="scope && scope !== 'system'"
    v-model="target"
    class="entry choice"
    :aria-label="history ? '历史目标' : '试算目标'"
    :required="!history"
  >
    <option value="">{{ history ? '全部' : '选择' }}{{ scopes[scope] }}</option>
    <option v-for="item in choices(options, scope)" :key="item.code" :value="item.code">
      {{ item.code }}{{ item.name ? ' · ' + item.name : '' }}
    </option>
  </select>
</template>
<style scoped>
@import './trial.css';
.range {
  display: flex;
  align-items: center;
  gap: 9px;
  max-width: 100%;
  color: var(--text);
}
.account-picker,
.choice {
  width: 220px;
  max-width: 100%;
}
@media (max-width: 600px) {
  .range,
  .account-picker,
  .choice {
    width: 100%;
  }
  .range .entry {
    flex: 1;
  }
}
</style>
