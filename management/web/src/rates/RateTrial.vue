<script setup lang="ts">
import { reactive, shallowRef, watch } from 'vue'
import { api, errorText } from '../api'
import { labels, choices, title, conditions, type Rule } from './model'
const props = defineProps<{ account: string }>()
const emit = defineEmits<{ close: [] }>()
interface Source {
  batch: string
  rule: Rule
  percent: string
  fixed: string
  amount: string
  tier: number
}
interface Quote {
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
const form = reactive({
  account: props.account,
  contract: '',
  day: '',
  price: '',
  lots: 1,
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
  result.value = undefined
  error.value = ''
})
async function calculate() {
  if (busy.value) return
  busy.value = true
  result.value = undefined
  error.value = ''
  const payload = {
    ...form,
    pair: form.mode === 'larger' ? form.contract : form.mode === 'spread' ? form.pair : '',
    pairPrice: form.mode === 'single' ? '' : form.pairPrice,
    pairLots: form.mode === 'single' ? 0 : form.mode === 'spread' ? form.lots : form.pairLots,
  }
  try {
    result.value = await api<Result>('/api/rates/trial', {
      method: 'POST',
      body: JSON.stringify(payload),
    })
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
    title="保证金与手续费试算"
    @close="emit('close')"
  >
    <div class="rate-ui">
      <form @submit.prevent="calculate">
        <fieldset class="rgrid" :disabled="busy">
          <label>账户编号<input v-model.trim="form.account" maxlength="18" required /></label>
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
        </fieldset>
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
                  i === 2 ? '交易所费用 + 公司加收' : '公司标准与交易所底线取较大值'
                }}
              </p>
              <template
                v-for="source in [quote.floor, quote.company]"
                :key="source?.batch + String(source?.rule.scope)"
              >
                <p v-if="source">
                  {{ title(source.rule) }} · 申请 #{{ source.batch }} v{{ source.rule.version }} ·
                  {{ conditions(source.rule) }}<br />
                  {{ source.percent }}% + {{ source.fixed }} /{{
                    source.rule.mode === 'spread' ? '组' : '手'
                  }}<span v-if="source.tier"> · 满 {{ source.tier }} 手档</span>
                  <span v-if="i === 2">
                    · 最低 {{ source.rule.minimum }} · 减免 {{ source.rule.discount }}% · 返还
                    {{ source.rule.rebate }}%</span
                  >
                  　<strong>{{ source.amount }} {{ result.currency }}</strong>
                </p>
              </template>
            </template>
          </div></template
        >
        <p class="muted">
          同币种规则按账户、账户组、合约、品种、系统默认顺序择一。分项金额仅供展示，合计按精确值计算后舍入。
        </p>
      </div>
    </div>
  </el-dialog>
</template>
<style scoped>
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
