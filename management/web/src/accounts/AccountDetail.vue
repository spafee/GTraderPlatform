<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { useSession } from '../session'
import TradeDrawer from './TradeDrawer.vue'
import { Pencil } from '@lucide/vue'
import type { Account } from '../types'
import { money, percent, riskHigh, riskPercent } from '../format'
const props = defineProps<{ account: Account; admin: boolean }>()
defineEmits<{ edit: [] }>()
const session = useSession()
const trades = shallowRef(false)
const tab = shallowRef('资金')
const fields = computed(() => {
  const a = props.account
  if (tab.value === '权限')
    return [
      ['交易权限', a.status],
      ['开仓', a.status === '正常' ? '允许' : '禁止'],
      ['平仓', a.status === '已冻结' ? '禁止' : '允许'],
      ['管理配置版本', 'V' + a.version],
    ]
  if (tab.value === '费率')
    return [
      ['适用品种', 'IF · 股指期货'],
      ['保证金率', percent(a.marginRate)],
      ['开仓手续费', percent(a.openRate)],
      ['平昨手续费', percent(a.closeRate)],
      ['平今手续费', percent(a.todayRate)],
      ['管理配置版本', 'V' + a.version],
    ]
  return [
    ['币种', 'CNY'],
    ['账户权益', money(a.equity)],
    ['可用资金', money(a.available)],
    ['占用保证金', money(a.margin)],
    ['当日盈亏', money(a.pnl, true)],
    ['当日手续费', money(a.fee)],
  ]
})
</script>
<template>
  <section class="panel detail" aria-label="账户详情">
    <div class="phead">
      <h2>账户详情</h2>
      <button v-if="admin" class="link" @click="$emit('edit')"><Pencil :size="14" />编辑配置</button>
    </div>
    <div class="identity">
      <b>{{ account.name }}</b>
      <div class="muted num">{{ account.id }} · {{ account.group }} · {{ account.status }}</div>
    </div>
    <div class="tabs">
      <button v-for="t in ['资金', '权限', '费率']" :key="t" :aria-pressed="tab === t" @click="tab = t">
        {{ t }}
      </button>
    </div>
    <dl>
      <div v-for="[key, value] in fields" :key="key">
        <dt>{{ key }}</dt>
        <dd class="num">{{ value }}</dd>
      </div>
    </dl>
    <div v-if="tab === '资金'" class="risk">
      <div class="row">
        <span>风险度</span
        ><b :class="{ warn: riskHigh(account.risk) }">{{ riskPercent(account.risk) }}</b>
      </div>
      <meter
        v-if="account.risk !== null"
        aria-label="风险度"
        min="0"
        max="100"
        :value="Number(account.risk)"
      ></meter>
      <small>{{
        account.risk === null ? '权益为零，风险度不可用' : '占用保证金占权益比例 · 预警线 65%'
      }}</small>
    </div>
    <p v-else>仅用于离线管理。该配置不更改资金快照，未下发交易核心。</p>
    <div v-if="session.can('trades.read')" class="trades">
      <button class="link" @click="trades = true">查看委托、成交与持仓</button>
    </div>
    <TradeDrawer
      v-if="trades && session.can('trades.read')"
      :account="account"
      @close="trades = false"
    />
  </section>
</template>
<style scoped>
.trades {
  padding: 6px var(--pad) 12px;
}
.detail {
  align-self: start;
  position: sticky;
  top: 14px;
  font-size: 13px;
}
.identity {
  padding: 12px var(--pad) 18px;
  border-top: 1px solid var(--line);
  overflow-wrap: anywhere;
}
.identity b {
  font-size: 17px;
  display: block;
  margin-bottom: 5px;
}
.tabs {
  display: flex;
  margin: 0 var(--pad);
  background: var(--soft);
  border-radius: 7px;
  padding: 3px;
}
.tabs button {
  flex: 1;
  line-height: 30px;
  min-width: 0;
  color: var(--text);
}
.tabs button[aria-pressed='true'] {
  background: white;
  box-shadow: 0 1px 3px #13284a16;
  border-radius: 5px;
  color: var(--accent);
  font-weight: 600;
}
dl,
.risk,
p {
  margin: 0;
  padding: 15px var(--pad);
}
dl div,
.row {
  display: flex;
  justify-content: space-between;
  line-height: 32px;
}
dt,
small,
p {
  color: var(--muted);
}
dd {
  margin: 0;
  font-weight: 570;
}
.risk,
p {
  border-top: 1px solid var(--line);
}
meter {
  width: 100%;
  height: 10px;
  display: block;
  margin: 6px 0 10px;
}
meter::-webkit-meter-optimum-value {
  background: var(--accent);
}
.risk:has(.warn) meter::-webkit-meter-optimum-value {
  background: var(--warn);
}
</style>
