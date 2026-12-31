<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { useSession } from '../session'
import AccountTrades from './AccountTrades.vue'
import TradeDrawer from './TradeDrawer.vue'
import { Pencil } from '@lucide/vue'
import { statusLabel, type Account, type PortfolioRow } from '../types'
import { draftNote } from './directory'
import { money, percent, riskHigh, riskPercent } from '../format'
const props = defineProps<{ account: PortfolioRow; admin: boolean }>()
defineEmits<{ edit: [row: Account] }>()
const session = useSession()
const trades = shallowRef(false)
const tab = shallowRef('资金')
const fields = computed(() => {
  const a = props.account
  if ('term' in a) {
    if (tab.value === '权限')
      return [
        ['交易账户', a.id],
        ['账户状态', '不可用'],
        ['交易权限', '未提供授权凭据'],
      ]
    if (tab.value === '费率')
      return [
        ['每手保证金', money(a.marginPerLot)],
        ['每手手续费', money(a.feePerLot)],
        ['单位', '原始最小单位'],
      ]
    return [
      ['交易日', a.day],
      ['交易段', a.term],
      ['单位', '原始最小单位'],
      ['期初余额', money(a.opening)],
      ['余额', money(a.equity)],
      ['余额变动', money(a.pnl, true)],
      ['可用资金', money(a.available)],
      ['已用保证金', money(a.margin)],
      ['冻结保证金', money(a.frozenMargin)],
      ['手续费', money(a.fee)],
      ['冻结手续费', money(a.frozenFee)],
      ['每手保证金', money(a.marginPerLot)],
      ['每手手续费', money(a.feePerLot)],
      ['在途手数', a.working],
      ['成交手数', a.filled],
    ]
  }
  if (tab.value === '权限')
    return [
      ['账户状态', statusLabel(a.status)],
      ['主子关系', a.level === '独立账户' ? '待归类' : a.level],

      ['账户类型', a.type],
      ['管理配置版本', 'V' + a.version],
    ]
  if (tab.value === '费率')
    return [
      ['旧模拟草稿', 'IF · 股指期货'],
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
    ['持仓保证金', money(a.margin)],
    ['冻结保证金', money(a.frozenMargin)],
    ['冻结手续费', money(a.frozenFee)],
    ['资金申请冻结', money(a.held)],
    ['当日盈亏', money(a.pnl, true)],
    ['当日手续费', money(a.fee)],
  ]
})
</script>
<template>
  <section class="panel detail" aria-label="账户详情">
    <div class="phead">
      <h2>账户详情</h2>
      <button
        v-if="admin && 'version' in account && account.status !== '已销户'"
        class="link"
        @click="$emit('edit', account)"
      >
        <Pencil :size="14" />编辑配置
      </button>
    </div>
    <div class="identity">
      <b>{{ account.name }}</b>
      <div class="muted num">
        {{ account.id }} · {{ account.group }} ·
        {{ 'term' in account ? '交易账户只读' : statusLabel(account.status) }}
      </div>
    </div>
    <RouterLink
      v-if="session.admin"
      class="link"
      :to="{
        path: '/account-links',
        query: 'term' in account ? { original: account.id } : { account: account.id },
      }"
      >{{
        'term' in account
          ? account.internal
            ? '已关联 ' + account.internal
            : '关联内部账户'
          : '查看账户关联'
      }}</RouterLink
    >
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
        <span>{{ 'term' in account ? '保证金占比' : '风险度' }}</span><b
          :class="{ warn: riskHigh(account.risk) }"
          >{{ 'term' in account ? percent(account.risk) : riskPercent(account.risk) }}</b
        >
      </div>
      <meter
        v-if="account.risk !== null"
        aria-label="风险度"
        min="0"
        max="100"
        :value="Number(account.risk)"
      ></meter>
      <small>{{
        'term' in account
          ? account.risk === null
            ? '余额非正，占比不可用'
            : '已用保证金占余额比例 · 管理预警线 65%'
          : account.risk === null
            ? '权益为零，风险度不可用'
            : '占用保证金占权益比例 · 预警线 65%'
      }}</small>
    </div>
    <p v-else-if="'term' in account">
      {{ tab === '费率' ? '列示本段实际计费金额。' : '交易记录不能证明当前授权。' }}
    </p>
    <p v-else>{{ tab === '费率' ? draftNote : '账户状态与具体交易权限分别管理，未下发交易系统。' }}</p>
    <div
      v-if="session.user?.dataProfile === 'runtime' && session.can('trades.read')"
      class="toolbar trades"
    >
      <button class="link" @click="trades = true">查看委托、成交与持仓</button>
      <AccountTrades v-if="trades" :key="account.id" :account="account" @close="trades = false" />
      <RouterLink
        v-if="'term' in account && session.can('funds.read')"
        class="link"
        :to="{ path: '/funds', query: { q: account.id, term: account.term } }"
        >查看本段资金</RouterLink
      >
    </div>
    <template v-if="'version' in account">
      <div class="toolbar trades">
        <RouterLink
          v-if="tab === '资金' && session.can('funds.read')"
          class="link"
          :to="{ path: '/funds', query: { account: account.id } }"
          >分币种资金</RouterLink
        >
        <RouterLink class="link" :to="{ path: '/directory', query: { account: account.id } }"
          >内部交易账户</RouterLink
        >
        <RouterLink
          v-if="tab === '权限' && session.can('mandates.read')"
          class="link"
          :to="{ path: '/mandates', query: { account: account.id } }"
          >交易权限</RouterLink
        >
        <RouterLink
          v-if="tab === '费率' && session.can('rates.read')"
          class="link"
          :to="{ path: '/rates', query: { account: account.id } }"
          >费率管理</RouterLink
        >
      </div>
      <div v-if="session.user?.dataProfile !== 'runtime' && session.can('trades.read')" class="trades">
        <button class="link" @click="trades = true">查看委托、成交与持仓</button>
      </div>
      <TradeDrawer
        v-if="trades && session.user?.dataProfile !== 'runtime' && session.can('trades.read')"
        :account="account"
        @close="trades = false"
      />
    </template>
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
