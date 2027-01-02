<script setup lang="ts">
import { reactive, shallowRef, watch } from 'vue'
import AccountTree from '../accounts/AccountTree.vue'
import { useSession } from '../session'
import { api, errorText } from '../api'
import { labels, choices, title, conditions, price, tierPeriods, type Rule } from './model'
const session = useSession()
const treeOpen = shallowRef(false)
const props = defineProps<{ account: string; batch?: string }>()
const emit = defineEmits<{ close: [] }>()
interface Source {
  batch: string
  rule: Rule
  percent: string
  fixed: string
  amount: string
  tier: number
  tierLots?: number
}
interface Quote {
  exchangeCost?: string
  companyIncome?: string
  discountAmount?: string
  rebateAmount?: string
  amount?: string
  missing?: string
  floor?: Source
  company?: Source
  side: 'long' | 'short'
  notional?: string
}
interface Result {
  currency: string
  rounding: string
  digits: number
  margin: Quote
  fee: Quote
  opposite?: Quote
  market: string
  product: string
  multiplier: number
}
interface Impact {
  batch: string
  before: Result
  after: Result
  marginDelta?: string
  feeDelta?: string
}
const impact = shallowRef<Impact>()
const form = reactive({
  account: props.account,
  contract: '',
  day: '',
  price: '',
  lots: 1,
  priorDayLots: '' as number | '',
  priorMonthLots: '' as number | '',
  side: 'long',
  hedge: 'spec',
  holding: 'day',
  event: 'normal',
  action: 'open',
  mode: 'single',
  pair: '',
  pairPrice: '',
  pairLots: 1,
})
const result = shallowRef<Result>(),
  error = shallowRef(''),
  busy = shallowRef(false)
const methods: Record<string, string> = {
  half_up: '四舍五入',
  half_even: '银行家舍入',
  truncate: '截断',
}
watch(form, () => {
  impact.value = undefined
  result.value = undefined
  error.value = ''
})
function pickAccount(id: string) {
  treeOpen.value = false
  if (!busy.value) form.account = id
}
async function calculate() {
  if (busy.value) return
  for (const n of [form.priorDayLots, form.priorMonthLots]) {
    if (n !== '' && (!Number.isSafeInteger(n) || n < 0 || n > Number.MAX_SAFE_INTEGER - form.lots)) {
      error.value = '请核对本笔前累计手数'
      return
    }
  }
  if (
    form.priorDayLots !== '' &&
    form.priorMonthLots !== '' &&
    form.priorDayLots > form.priorMonthLots
  ) {
    error.value = '本笔前的当日累计手数不能高于当月累计手数'
    return
  }
  busy.value = true
  impact.value = undefined
  result.value = undefined
  error.value = ''
  const payload = {
    ...form,
    priorDayLots: form.priorDayLots === '' ? undefined : form.priorDayLots,
    priorMonthLots: form.priorMonthLots === '' ? undefined : form.priorMonthLots,
    pair: form.mode === 'larger' ? form.contract : form.mode === 'spread' ? form.pair : '',
    pairPrice: form.mode === 'single' ? '' : form.pairPrice,
    pairLots: form.mode === 'single' ? 0 : form.mode === 'spread' ? form.lots : form.pairLots,
  }
  try {
    const options = { method: 'POST', body: JSON.stringify(payload) }
    if (props.batch) {
      const change = await api<Impact>('/api/rates/trial?id=' + encodeURIComponent(props.batch), options)
      if (change.batch !== props.batch) throw new Error('申请编号不一致，请重新打开申请')
      impact.value = change
      result.value = change.after
    } else result.value = await api<Result>('/api/rates/trial', options)
  } catch (e) {
    error.value = errorText(e)
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    width="min(800px,94vw)"
    :title="batch ? '费率调整试算 #' + batch : '保证金与手续费试算'"
    @close="emit('close')"
  >
    <div class="rate-ui">
      <p v-if="batch" class="muted">
        仅模拟此申请获批后的结果。按输入的账户、合约和交易日计算，未修改生效规则。
      </p>
      <form @submit.prevent="calculate">
        <fieldset class="rgrid" :disabled="busy">
          <div class="trial-account">
            <label for="trial-account-id">账户编号</label>
            <button
              v-if="session.can('accounts.read')"
              type="button"
              class="link"
              @click="treeOpen = true"
            >
              从主子账户树选择
            </button>
            <input id="trial-account-id" v-model.trim="form.account" maxlength="18" required />
          </div>
          <label>合约代码<input v-model.trim="form.contract" maxlength="24" required /></label>
          <label>交易日<input v-model="form.day" type="date" required /></label>
          <label>成交价格<input v-model.trim="form.price" inputmode="decimal" required /></label>
          <label
            >手数<input v-model.number="form.lots" type="number" min="1" max="999999999" required
          /></label>
          <label v-for="(v, k) in labels" :key="k"
            >{{ v }}
            <select v-model="form[k]">
              <option v-for="(label, key) in choices[k]" :key="key" :value="key">
                {{ label }}
              </option>
            </select>
          </label>
          <template v-if="form.mode !== 'single'">
            <label v-if="form.mode === 'spread'"
              >配对合约<input v-model.trim="form.pair" required
            /></label>
            <label>反向价格<input v-model.trim="form.pairPrice" inputmode="decimal" required /></label>
            <label v-if="form.mode === 'larger'"
              >反向手数<input v-model.number="form.pairLots" type="number" min="1" required
            /></label>
          </template>
          <label
            >本笔前当日手数<input
              v-model.number="form.priorDayLots"
              type="number"
              min="0"
              placeholder="日累计阶梯必填"
          /></label>
          <label
            >本笔前当月手数<input
              v-model.number="form.priorMonthLots"
              type="number"
              min="0"
              placeholder="月累计阶梯必填"
          /></label>
        </fieldset>
        <p class="muted">
          累计手数按账户、合约和交易日统计，跨方向与动作。首次成交请填 0，留空表示未知。
        </p>
        <p class="muted">
          手动选择调整情景。大边取同合约双向较高保证金，组合按同市场一比一反向两腿名义金额合计计算，手续费只算主腿。
        </p>
        <div class="rbar end">
          <el-button @click="emit('close')">关闭</el-button
          ><el-button type="primary" native-type="submit" :loading="busy">开始试算</el-button>
        </div>
      </form>
      <p v-if="error" class="negative" role="alert">{{ error }}</p>
      <div v-if="result" role="status">
        <p>
          {{ result.market }} · {{ result.product }} · 乘数 {{ result.multiplier }} ·
          {{ result.currency }}　{{
            result.rounding ? methods[result.rounding] + ' ' + result.digits + ' 位' : '币种规则不可用'
          }}
        </p>
        <template v-if="impact">
          <table class="comparison" aria-label="本次费率调整影响">
            <thead>
              <tr>
                <th>项目</th>
                <th>当前</th>
                <th>拟调整</th>
                <th>差额</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="key in ['margin', 'fee'] as const" :key="key">
                <th>{{ key === 'margin' ? '保证金' : '手续费' }}</th>
                <td :title="impact.before[key].missing">{{ impact.before[key].amount ?? '不可用' }}</td>
                <td>{{ impact.after[key].amount ?? '不可用' }}</td>
                <td>{{ (key === 'margin' ? impact.marginDelta : impact.feeDelta) ?? '不可用' }}</td>
              </tr>
            </tbody>
          </table>
          <p v-if="impact.before.margin.missing" class="warn">
            当前保证金 · {{ impact.before.margin.missing }}
          </p>
          <p v-if="impact.before.fee.missing" class="warn">
            当前手续费 · {{ impact.before.fee.missing }}
          </p>
          <strong>拟调整后的计价依据</strong>
        </template>
        <template v-for="(quote, i) in [result.margin, result.opposite, result.fee]" :key="i">
          <div v-if="quote" class="summary">
            <div class="rhead">
              {{ ['保证金', '另一侧保证金', '手续费'][i] }}　{{
                quote.amount ? quote.amount + ' ' + result.currency : '不可用'
              }}
            </div>
            <p v-if="quote.missing" class="warn">{{ quote.missing }}</p>
            <template v-else>
              <p>
                {{ choices.side[quote.side] }} · 名义金额 {{ quote.notional }}　{{
                  i === 2 ? '交易所成本 + 公司净收入' : '公司标准与交易所底线取较大值'
                }}
              </p>
              <dl v-if="i === 2" class="net">
                <div
                  v-for="(amount, label) in {
                    交易所成本: quote.exchangeCost,
                    公司减免: quote.discountAmount,
                    公司返还: quote.rebateAmount,
                    公司净收入: quote.companyIncome,
                  }"
                  :key="label"
                >
                  <dt>{{ label }}</dt>
                  <dd>{{ amount || '不可用' }}</dd>
                </div>
              </dl>
              <template
                v-for="source in [quote.floor, quote.company]"
                :key="source?.batch + String(source?.rule.scope)"
              >
                <p v-if="source">
                  {{ title(source.rule) }} · 申请 #{{ source.batch }} v{{ source.rule.version }} ·
                  {{ conditions(source.rule) }}<br />
                  {{ price({ ...source.rule, percent: source.percent, fixed: source.fixed }) }}
                  <span v-if="source.rule.tiers?.length">
                    · {{ tierPeriods[source.rule.tierBasis || 'fill'] }}
                    {{ source.tierLots ?? '不可用' }} 手 ·
                    {{ source.tier ? '满 ' + source.tier + ' 手档' : '基础档' }}</span
                  >
                  <span
                    v-if="
                      i === 2 && source.rule.scope !== 'exchange' && source.rule.pricing !== 'follow'
                    "
                  >
                    · 减免 {{ source.rule.discount }}% · 返还 {{ source.rule.rebate }}%</span
                  >
                  　<strong
                    >{{ i === 2 && source.rule.scope !== 'exchange' ? '净收入 ' : ''
                    }}{{ source.amount }} {{ result.currency }}</strong
                  >
                </p>
              </template>
            </template>
          </div></template
        >
        <p class="muted">
          按当前归属和市场路由试算。同币种规则按账户、主账户、账户组、柜台账户、合约、品种、系统默认顺序择一。分项金额仅供展示，合计按精确值计算后舍入。
        </p>
      </div>
    </div>
    <AccountTree
      v-if="treeOpen && session.can('accounts.read')"
      @pick="pickAccount"
      @close="treeOpen = false"
    />
  </el-dialog>
</template>
<style scoped>
.trial-account {
  display: grid;
  grid-template-columns: 1fr auto;
  align-items: center;
  row-gap: 5px;
}
.trial-account input {
  grid-column: 1 / -1;
  width: 100%;
  box-sizing: border-box;
}
.comparison {
  width: 100%;
  table-layout: fixed;
  border-collapse: collapse;
  font-variant-numeric: tabular-nums;
  margin: 12px 0;
}
.comparison :is(td, th) {
  text-align: right;
  padding: 8px 4px;
  border-bottom: 1px solid var(--line);
  overflow-wrap: anywhere;
}
.comparison th:first-child {
  text-align: left;
  width: 4em;
}

.net {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 10px;
  margin: 10px 0;
  background: var(--paper);
  padding: 10px;
  border-radius: 6px;
}
.net dt {
  color: var(--muted);
}
.net dd {
  margin: 4px 0 0;
  font-variant-numeric: tabular-nums;
  color: var(--ink);
  text-align: right;
}
@media (max-width: 520px) {
  .net {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
}

fieldset {
  margin: 0;
  padding: 0;
  border: 0;
  min-width: 0;
}
strong {
  color: var(--ink);
}
</style>
