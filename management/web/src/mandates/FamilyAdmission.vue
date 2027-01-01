<script setup lang="ts">
import { computed, onUnmounted, ref, shallowRef, watch } from 'vue'
import { api, errorText } from '../api'
import { useRead } from '../useRead'
import { rights, quantityText, type TradePurpose, type Caps, type Usage } from './model'
import TraderAccounts from './TraderAccounts.vue'
import AccountPicker from '../shared/AccountPicker.vue'
import type { Profile } from '../accounts/directory'

const props = defineProps<{ account: string; day: string }>()
defineEmits<{ close: [] }>()
type Cost = { amount?: string; company?: { batch: string }; floor?: { batch: string } }
type Decision = {
  iocPrice?: string
  caps?: Caps
  before?: Usage
  strategy?: string
  batch: number
  account: string
  reason: string
  master: string
  vendor: string
  counter: string
  counterVersion: number
  masterScope?: import('./model').ScopeReceipt
  grant: string
  revision: number
  fundVersion: number
  quote: { currency: string; margin: Cost; fee: Cost }
  executed: number
  cancelled: number
  working: number
  position: number
  token: string
  remaining: string
  familyRemaining: string
  filledMargin: string
  filledFee: string
  released?: string
  realized?: string
}
const account = ref(props.account)
const trader = ref('')
const at = ref(props.day + 'T02:00')
const { data: profile, error: profileError } = useRead<Profile>(
  computed(() => (account.value ? '/api/accounts/' + account.value + '/profile' : '')),
)
const draft = ref({
  contract: '',
  direction: 'buy',
  offset: 'open',
  purpose: 'speculation' as TradePurpose,
  mode: 'manual',
  strategy: '',
  price: '',
  lots: 1,
  filled: 0,
  cancel: false,
})
const market = ref(false)
const depth = ref({ sequence: 1, bid: '', ask: '', bidLots: 1, askLots: 1 })
const nextBatch = ref(false)
const carry = ref(false)
watch([account, () => draft.value.offset], () => {
  carry.value = false
})
function order() {
  const time = at.value + ':00Z'
  const m = market.value
  return {
    ...draft.value,
    strategy: draft.value.mode === 'strategy' ? draft.value.strategy : '',
    batch: 1,
    account: account.value,
    trader: trader.value,
    contract: draft.value.contract.trim().toUpperCase(),
    day: props.day,
    at: time,
    action: 'order',
    orderType: m ? 'market' : 'limit',
    price: m ? '' : draft.value.price,
    filled: m ? 0 : draft.value.filled,
    cancel: m ? false : draft.value.cancel,
    marketTop: m ? { ...depth.value, exchange: time, received: time } : undefined,
    overnight: draft.value.offset === 'open' && carry.value,
  }
}
type Order = ReturnType<typeof order>
let serial = 0
const queue = ref<{ id: number; order: Order }[]>([])
const rows = shallowRef<Decision[]>([])
const error = ref('')
const busy = ref(false)
let active: AbortController | undefined
function invalidate() {
  active?.abort()
  active = undefined
  busy.value = false
  rows.value = []
  error.value = ''
}
onUnmounted(invalidate)

watch([queue, at], invalidate, { deep: true, flush: 'sync' })
function add() {
  const q = order()
  if (
    !q.account ||
    !q.trader ||
    !q.contract ||
    (!q.marketTop && !q.price) ||
    !at.value ||
    queue.value.length >= 64
  )
    return
  if (q.cancel && q.filled >= q.lots) {
    error.value = '全部成交后没有剩余挂单，请取消撤余。'
    return
  }
  if (q.marketTop) {
    const m = q.marketTop
    if (
      !Number.isInteger(m.sequence) ||
      !Number.isInteger(m.askLots) ||
      !Number.isInteger(m.bidLots) ||
      !m.bid ||
      !m.ask
    ) {
      error.value = '请填写模拟买卖一档和盘口序号。'
      return
    }
    if (
      queue.value.some(
        ({ order }) =>
          order.contract === q.contract && order.marketTop && order.marketTop.sequence >= m.sequence,
      )
    ) {
      error.value = '同一合约请使用新的模拟盘口，序号须递增。'
      return
    }
  }
  const previous = queue.value.at(-1)
  if (previous) q.batch = previous.order.batch + Number(nextBatch.value)
  queue.value.push({ id: ++serial, order: q })
  if (q.marketTop) depth.value = { ...depth.value, sequence: q.marketTop.sequence + 1, bid: '', ask: '' }
  nextBatch.value = false
}
function remove(index: number) {
  const [removed] = queue.value.splice(index, 1)
  if (!queue.value.some((item) => item.order.batch === removed.order.batch)) {
    for (const { order } of queue.value) {
      if (order.batch > removed.order.batch) order.batch--
    }
  }
  if (!queue.value.length) nextBatch.value = false
}
async function run() {
  invalidate()
  const controller = new AbortController()
  active = controller
  busy.value = true
  try {
    const result = await api<{ orders: Decision[]; offline: boolean }>('/api/mandates/family', {
      method: 'POST',
      signal: controller.signal,
      body: JSON.stringify({ orders: queue.value.map((x) => x.order) }),
    })
    if (active !== controller) return
    if (
      !result.offline ||
      result.orders.length !== queue.value.length ||
      result.orders.some(
        (r, i) =>
          (r.strategy ?? '') !== queue.value[i].order.strategy ||
          r.batch !== queue.value[i].order.batch ||
          r.account !== queue.value[i].order.account ||
          (!r.token && !r.reason),
      )
    )
      throw Error('批次回执不匹配，请重新联验')
    rows.value = result.orders
  } catch (e) {
    if (active === controller) error.value = errorText(e)
  } finally {
    if (active === controller) busy.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    title="主子账户核心联验"
    width="min(880px,96vw)"
    @close="$emit('close')"
  >
    <p class="muted">
      交易日 {{ day }} ·
      仅离线模拟日内限价或市价开平仓。平仓只匹配此前批次已成交且未占用的今仓，须有平今权限。普通平仓还需核准优先平今。每次从同一主户、同币种的资金快照开始，不发送委托，不修改账户资金。
    </p>
    <form @submit.prevent="add">
      <fieldset :disabled="busy">
        <label
          >交易时刻（UTC）<input v-model="at" type="datetime-local" required :disabled="!!queue.length"
        /></label>
        <label>内部交易账户<AccountPicker v-model="account" label="联验账户" /></label>
        <label
          >交易员编号<input
            v-model.trim="trader"
            required
            maxlength="32"
            list="linked-traders"
            placeholder="选择或输入编号" /><datalist id="linked-traders">
            <option v-for="v in profile?.bindings.traders" :key="v" :value="v" /></datalist
        ></label>
        <label
          >合约<input v-model.trim="draft.contract" required maxlength="24" placeholder="如 IF2701"
        /></label>
        <label
          >方向<select v-model="draft.direction">
            <option value="buy">买</option>
            <option value="sell">卖</option>
          </select></label
        >
        <label
          >开平<select v-model="draft.offset">
            <option value="open">开仓</option>
            <option value="closeToday">平今</option>
            <option value="close">平仓（仅今仓）</option>
          </select></label
        >
        <label v-if="draft.offset === 'open'" class="check"
          ><input v-model="carry" type="checkbox" />按隔夜费率预留</label
        >
        <label
          >用途<select v-model="draft.purpose">
            <option value="speculation">投机</option>
            <option value="hedge">套保</option>
            <option value="arbitrage">套利（单腿）</option>
          </select></label
        >
        <label
          >方式<select v-model="draft.mode">
            <option value="manual">手动</option>
            <option value="strategy">策略</option>
            <option value="algorithm">程序化</option>
          </select></label
        >
        <label v-if="draft.mode === 'strategy'"
          >策略编号<input
            v-model.trim="draft.strategy"
            maxlength="32"
            pattern="[A-Za-z0-9][A-Za-z0-9_.\-]{0,31}"
            placeholder="选填，如 S01"
        /></label>
        <label
          >委托类型<select v-model="market">
            <option :value="false">限价</option>
            <option :value="true">市价（最优一档，余撤）</option>
          </select></label
        >
        <template v-if="market">
          <label>模拟买一价<input v-model.trim="depth.bid" required inputmode="decimal" /></label>
          <label
            >买一手数<input
              v-model.number="depth.bidLots"
              type="number"
              required
              min="1"
              max="999999999"
          /></label>
          <label>模拟卖一价<input v-model.trim="depth.ask" required inputmode="decimal" /></label>
          <label
            >卖一手数<input
              v-model.number="depth.askLots"
              type="number"
              required
              min="1"
              max="999999999"
          /></label>
          <label
            >盘口序号<input
              v-model.number="depth.sequence"
              type="number"
              required
              min="1"
              max="999999999"
          /></label>
          <small>盘口时间取本次交易时刻。买入取卖一，卖出取买一，未成交部分立即撤销。</small>
        </template>
        <label v-else
          >委托限价<input v-model.trim="draft.price" inputmode="decimal" required placeholder="输入价格"
        /></label>
        <label
          >委托手数<input v-model.number="draft.lots" required type="number" min="1" max="999999999"
        /></label>
        <label v-if="!market"
          >模拟成交手数<input
            v-model.number="draft.filled"
            required
            type="number"
            min="0"
            :max="draft.lots"
        /></label>
        <label v-if="!market" class="check"><input v-model="draft.cancel" type="checkbox" />撤余</label>
        <label class="check"
          ><input v-model="nextBatch" type="checkbox" :disabled="!queue.length" />另起下一批</label
        >
        <el-button native-type="submit" :disabled="!account || queue.length >= 64 || busy"
          >加入批次</el-button
        >
      </fieldset>
    </form>
    <p v-if="carry" class="muted">须有隔夜持仓权限。仅按隔夜规则预留，未执行跨日结转。</p>
    <p v-if="profileError" class="negative">{{ profileError }}</p>
    <p v-else-if="profile" class="muted">
      本户绑定交易员 · {{ profile.bindings.traders.join('、') || '未绑定' }}
    </p>
    <TraderAccounts :account="account" :trader="trader" :day="day" @select="account = $event" />
    <p>待验 {{ queue.length }} / 64 笔 · 每批先预占，再处理成交和撤余。下一批沿用余款、挂单和持仓。</p>
    <div class="list" role="status">
      <article v-for="({ id, order: q }, i) in queue" :key="id">
        <el-button link :disabled="busy" @click="remove(i)">移除</el-button>
        <strong
          >第 {{ q.batch }} 批 · 第 {{ i + 1 }} 笔　{{ q.account }} · {{ q.trader }}　{{ q.contract }}
          {{ q.direction === 'buy' ? '买' : '卖'
          }}{{ q.offset === 'open' ? '开仓' : q.offset === 'closeToday' ? '平今' : '平仓' }}
          {{ q.lots }} 手 {{ q.marketTop ? '· 市价余撤' : '× ' + q.price }}</strong
        >
        <div>
          {{ rights[q.purpose] }} · <template v-if="q.overnight">隔夜预留 · </template>
          {{ q.mode === 'manual' ? '手动' : q.mode === 'strategy' ? '策略' : '程序化' }}
          {{ q.strategy }}
          <template v-if="q.marketTop">
            · 盘口 #{{ q.marketTop.sequence }} · 买一 {{ q.marketTop.bid }} × {{ q.marketTop.bidLots }} ·
            卖一 {{ q.marketTop.ask }} × {{ q.marketTop.askLots }}</template
          >
          <template v-else>
            · 成交 {{ q.filled }} 手
            {{
              q.cancel ? '并撤余' : q.filled < q.lots ? '· 剩余挂单 ' + (q.lots - q.filled) + ' 手' : ''
            }}</template
          >
        </div>
        <template v-if="rows[i]">
          <strong :class="rows[i].reason ? 'negative' : 'positive'">{{
            rows[i].reason || '模拟准入 #' + rows[i].token
          }}</strong>
          <div v-if="rows[i].caps && rows[i].before">
            {{ quantityText(rows[i].caps!, rows[i].before!) }}
          </div>
          <div v-if="rows[i].counter">
            主户 {{ rows[i].master }} → {{ rows[i].vendor }} {{ rows[i].counter }} v{{
              rows[i].counterVersion
            }}
            · 授权 #{{ rows[i].grant }} · 账户 v{{ rows[i].revision }}
          </div>
          <div v-if="rows[i].masterScope">
            主账户范围 #{{ rows[i].masterScope?.grant }} ·
            {{ rows[i].masterScope?.mode === 'restrict' ? '取主子交集' : '独立授权' }}
          </div>
          <div v-if="rows[i].remaining">
            预占测算（{{ rows[i].quote.currency }}）　保证金 {{ rows[i].quote.margin.amount }}　手续费
            {{ rows[i].quote.fee.amount }}
            <div v-if="rows[i].token">
              核心回报 ·
              <template v-if="rows[i].iocPrice">市价成交价 {{ rows[i].iocPrice }} · </template>成交
              {{ rows[i].executed }} 手　已撤 {{ rows[i].cancelled }} 手　挂单
              {{ rows[i].working }} 手　截至该批本户该合约累计净持仓变化 {{ rows[i].position }} 手
            </div>
            <div v-if="rows[i].token && rows[i].executed">
              <template v-if="q.offset === 'open'">成交保证金 {{ rows[i].filledMargin }}</template>
              <template v-else
                >释放保证金 {{ rows[i].released ?? '—' }}　平仓盈亏
                {{ rows[i].realized ?? '—' }}</template
              >　成交手续费 {{ rows[i].filledFee }}
            </div>
            <div>批末本户可用 {{ rows[i].remaining }}　主子合计可用 {{ rows[i].familyRemaining }}</div>
            <small
              >资金 v{{ rows[i].fundVersion }} · 保证金批次
              {{ rows[i].quote.margin.company?.batch || rows[i].quote.margin.floor?.batch || '—' }} ·
              手续费批次 {{ rows[i].quote.fee.company?.batch || rows[i].quote.fee.floor?.batch }}</small
            >
          </div>
        </template>
      </article>
    </div>
    <p role="alert" v-if="error" class="negative">{{ error }}</p>
    <template #footer
      ><el-button @click="$emit('close')">关闭</el-button
      ><el-button type="primary" :loading="busy" :disabled="!queue.length" @click="run"
        >执行离线联验</el-button
      ></template
    >
  </el-dialog>
</template>
<style scoped>
fieldset {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(min(168px, 100%), 1fr));
  gap: 12px;
  align-items: end;
  border: 0;
  margin: 16px 0;
  padding: 0;
  min-width: 0;
}
label {
  display: grid;
  gap: 5px;
  font-size: 13px;
  min-width: 0;
}
input:not([type='checkbox']),
select {
  width: 100%;
  min-width: 0;
  box-sizing: border-box;
  border: 1px solid var(--line);
  border-radius: 6px;
  padding: 4px 8px;
  height: 32px;
  font: inherit;
  color: var(--ink);
  background: white;
}
.check {
  display: flex;
  align-items: center;
  height: 32px;
}
.list {
  max-height: 34vh;
  overflow: auto;
}
article {
  border-top: 1px solid var(--line);
  padding: 10px 4px;
  line-height: 1.7;
  overflow-wrap: anywhere;
}
article button {
  float: right;
}
p {
  margin: 8px 0;
}
</style>
