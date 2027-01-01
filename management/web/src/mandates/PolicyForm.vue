<script setup lang="ts">
import { ref, watch } from 'vue'
import { capFields, sets, rights, type Policy } from './model'
import CodeList from './CodeList.vue'
const policy = defineModel<Policy>({ required: true })
const counterText = ref('')
watch(
  policy,
  (p) => {
    counterText.value = p.counters?.join(', ') ?? ''
  },
  { immediate: true },
)
function updateCounters(text: string) {
  counterText.value = text
  policy.value.counters = text.split(/[,，;；\s]+/).filter(Boolean)
}
function toggleCounter(enabled: boolean) {
  policy.value.restrictCounters = enabled
  updateCounters('')
}
</script>
<template>
  <div class="scope-fields">
    <label>交易所<CodeList v-model="policy.markets" label="授权交易所" kind="exchange" /></label>
    <label>品种<CodeList v-model="policy.products" label="授权品种" kind="product" /></label>
    <label>合约<CodeList v-model="policy.contracts" label="授权合约" kind="contract" /></label>
  </div>
  <p class="muted">三项全空表示禁止交易。选择“授权范围内全部”将覆盖上级范围内今后新增的品种或合约。</p>
  <div class="parent-limit">
    <strong>下属子账户范围</strong>
    <select
      aria-label="下属子账户范围"
      :value="policy.childScope || ''"
      @change="
        policy.childScope = (($event.target as HTMLSelectElement).value ||
          undefined) as Policy['childScope']
      "
    >
      <option value="">不设置（普通授权）</option>
      <option value="restrict">不得超出以上范围</option>
      <option value="independent">按子账户独立授权</option>
    </select>
  </div>
  <p v-if="policy.childScope" class="muted">
    仅适用于交易主账户。{{
      policy.childScope === 'restrict'
        ? '各子账户仅可交易双方均授权的合约。以上三项全空时，子账户也不能提交新委托。'
        : '解除主账户的交易所、品种和合约限制。子账户仍需独立授权。'
    }}主账户授权到期、撤销或回执缺失时，子账户暂停新委托。
  </p>
  <div class="counter-scope">
    <label
      ><input
        type="checkbox"
        :checked="policy.restrictCounters"
        @change="toggleCounter(($event.target as HTMLInputElement).checked)"
      />仅允许指定柜台账户</label
    >
    <el-input
      v-if="policy.restrictCounters"
      :model-value="counterText"
      @update:model-value="updateCounters"
      aria-label="允许的柜台账户编号"
      placeholder="输入柜台账户编号，多个编号用逗号分隔"
      clearable
    />
  </div>
  <p class="muted">
    {{
      policy.restrictCounters
        ? '编号区分大小写。主账户切换到名单外的柜台时，拒绝新单，原委托仍归原柜台。'
        : '沿用主账户市场路由，主账户调整路由后按新路由核验。'
    }}
  </p>
  <div class="scope-fields">
    <label v-for="(label, key) in capFields" :key="key"
      >{{ label }}
      <el-input
        v-model="policy[key]"
        :aria-label="label"
        inputmode="numeric"
        placeholder="留空不加限额"
        clearable
        ><template #append>手</template></el-input
      >
    </label>
  </div>
  <p class="muted">
    每户每合约独立计算，所有交易员和策略共用。持仓按多空合计，持仓和当日开仓均含未成交开仓单。确认撤余后释放未成交量，平仓不恢复当日开仓额度。仅用于离线模拟。
  </p>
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
  <p v-if="policy.rights.includes('condition')" class="muted">
    模拟条件限价单还须授予限价单和策略交易权限。仅支持日内开仓，首次触发后即使拒绝或撤单也不再触发。
  </p>
</template>
<style scoped>
.parent-limit {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 12px;
  margin: 12px 0;
}
.parent-limit select {
  font: inherit;
  color: inherit;
  border: 1px solid var(--line);
  border-radius: 6px;
  padding: 6px 10px;
  background: var(--el-bg-color);
}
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
.counter-scope {
  display: grid;
  gap: 8px;
}
.counter-scope label,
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
