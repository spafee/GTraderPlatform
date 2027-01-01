<script setup lang="ts">
import { sets, rights, type Policy } from './model'
import CodeList from './CodeList.vue'
const policy = defineModel<Policy>({ required: true })
</script>
<template>
  <div class="scope-fields">
    <label>交易所<CodeList v-model="policy.markets" label="授权交易所" kind="exchange" /></label>
    <label>品种<CodeList v-model="policy.products" label="授权品种" kind="product" /></label>
    <label>合约<CodeList v-model="policy.contracts" label="授权合约" kind="contract" /></label>
  </div>
  <p class="muted">三项全空表示禁止交易。选择“授权范围内全部”将覆盖上级范围内今后新增的品种或合约。</p>
  <div class="rights">
    <div>
      <strong>下单来源</strong
      ><label
        ><input
          type="checkbox"
          :checked="policy.manual ?? true"
          @change="policy.manual = ($event.target as HTMLInputElement).checked"
        />手工交易</label
      >
    </div>
    <div v-for="s in sets" :key="s.name">
      <strong>{{ s.name }}</strong>
      <label v-for="key in s.keys" :key="key"
        ><input v-model="policy.rights" type="checkbox" :value="key" />{{ rights[key] }}</label
      >
    </div>
  </div>
</template>
<style scoped>
.scope-fields {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 10px;
}
.scope-fields label {
  display: grid;
  gap: 5px;
  min-width: 0;
}
p {
  margin: 8px 0 14px;
  font-size: 12px;
}
.rights {
  border-top: 1px solid var(--line);
  margin-bottom: 14px;
}
.rights div {
  display: grid;
  align-items: center;
  gap: 8px;
  grid-template-columns: 100px repeat(5, 1fr);
  min-height: 38px;
  border-bottom: 1px solid var(--line);
}
strong {
  font-size: 13px;
  font-weight: 500;
  color: var(--ink);
}
.rights label {
  display: flex;
  align-items: center;
  gap: 6px;
  cursor: pointer;
  min-height: 32px;
}
input {
  accent-color: var(--accent);
  width: 15px;
  height: 15px;
  margin: 0;
}
@media (max-width: 680px) {
  .scope-fields {
    grid-template-columns: minmax(0, 1fr);
  }
  .rights div {
    padding: 10px 0;
    grid-template-columns: 1fr 1fr;
    gap: 2px;
  }
  strong {
    grid-column: 1/-1;
  }
}
</style>
