<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { useSession } from '../session'
import { Timer, RefreshCw } from '@lucide/vue'
import { useRead } from '../useRead'
import type { Page } from './schema'

const states = {
  session: '交易时段',
  productClosed: '品种休市',
  productOutside: '不在品种交易时段内',
  break: '盘间休息',
  closed: '休市',
  outside: '不在已维护时段内',
  missing: '日历未维护',
}
const phases = { day: '日盘', night: '夜盘', auction: '集合竞价', break: '休市' }
const dates = { workday: '工作日', holiday: '节假日', special: '特殊交易日' }
interface Clock {
  product?: string
  arrangement?: string
  openAt?: string
  closeAt?: string
  market: string
  timezone: string
  local: string
  naturalDay: string
  tradingDay: string | null
  previous: string | null
  next: string | null
  phase: keyof typeof phases
  slot: string
  dayType: keyof typeof dates
  state: keyof typeof states
}
const props = defineProps<{ revision: number }>()
const query = shallowRef('')
const runtime = useSession().user?.dataProfile === 'runtime'
const market = shallowRef(runtime ? '' : 'SHFE')
const product = shallowRef('')
watch(market, () => {
  product.value = ''
})
const at = shallowRef(runtime ? new Date().toISOString().slice(0, 16) : '2026-12-24T13:00')
const markets = useRead<Page>(
  computed(() => '/api/ops/exchange?q=' + encodeURIComponent(query.value.trim())),
)
const path = computed(() =>
  market.value && at.value && at.value.length === 16
    ? '/api/market-clock?' +
      new URLSearchParams({
        market: market.value,
        ...(product.value ? { product: product.value } : {}),
        at: at.value + ':00Z',
      })
    : '',
)
const { data, error, refresh } = useRead<Clock>(path)
watch(
  () => props.revision,
  () => {
    refresh()
    markets.refresh()
  },
)
function now() {
  at.value = new Date().toISOString().slice(0, 16)
  refresh()
}
</script>
<template>
  <section class="panel clock" aria-label="市场时钟">
    <div class="toolbar">
      <h2><Timer :size="16" />市场时钟</h2>
      <el-select
        v-model="market"
        aria-label="时钟交易所"
        id="clock-market"
        filterable
        remote
        :remote-method="(value: string) => (query = value)"
        :no-data-text="markets.error.value || '无匹配交易所'"
      >
        <el-option
          v-for="r in markets.data.value?.items"
          :key="r.fields.code"
          :value="r.fields.code"
          :label="r.fields.code + ' · ' + r.fields.name"
        />
      </el-select>
      <label
        >品种<input
          v-model.trim="product"
          aria-label="时钟品种"
          placeholder="留空按市场"
          maxlength="32"
          size="12"
      /></label>
      <label>查询时刻（UTC）<input v-model="at" type="datetime-local" id="clock-at" required /></label>
      <button class="link" @click="now">当前时刻</button>
      <button class="icon" aria-label="刷新市场时钟" @click="refresh"><RefreshCw :size="16" /></button>
    </div>
    <div v-if="data" class="values" aria-live="polite">
      <div>
        <small>当地时间 · {{ data.timezone }}</small
        ><strong class="num"
          >{{ data.local.replace('T', ' ').slice(0, 16) }} {{ data.local.slice(19) }}</strong
        >
      </div>
      <div>
        <small>时段归属交易日</small><strong class="num">{{ data.tradingDay || '不可用' }}</strong>
      </div>
      <div>
        <small>交易安排{{ data.dayType ? ' · ' + dates[data.dayType] : '' }}</small>
        <strong :class="{ trading: data.state === 'session' }">{{
          data.state === 'session' ? phases[data.phase] + ' · ' + data.slot : states[data.state]
        }}</strong>
      </div>
      <div>
        <small>已维护的前后交易日</small
        ><strong class="num">{{ data.previous || '不可用' }}　/　{{ data.next || '不可用' }}</strong>
      </div>
    </div>
    <p v-else role="status">{{ error || (path ? '正在读取时段…' : '请选择交易所和完整查询时刻') }}</p>
    <p v-if="data?.product">
      {{ data.product }} ·
      {{
        data.arrangement === 'window'
          ? data.openAt?.replace('T', ' ') + ' 至 ' + data.closeAt?.replace('T', ' ') + '（当地时间）'
          : data.arrangement === 'closed'
            ? '品种休市'
            : '跟随市场'
      }}
    </p>
    <p>按离线日历预览，夜盘按时段所属交易日计算。此处查询不会切换系统日期。</p>
  </section>
</template>
<style scoped>
.clock {
  padding: 14px var(--pad);
  margin-bottom: var(--gap);
  color: var(--text);
}
h2,
label {
  display: flex;
  align-items: center;
  gap: 7px;
  flex-wrap: wrap;
}
h2 {
  margin-right: auto;
}
h2 svg {
  color: var(--accent);
}
label,
small,
p {
  color: var(--muted);
  font-size: 12px;
}
.el-select {
  width: min(225px, 100%);
}
input {
  color: var(--ink);
  padding: 6px 8px;
  border: 1px solid var(--line);
  border-radius: 6px;
  max-width: 100%;
  min-width: 0;
  font: inherit;
  background: var(--paper);
}
.values {
  display: grid;
  grid-template-columns: 1.35fr 1fr 1fr 1.4fr;
  gap: 12px;
  padding: 14px 0 2px;
  margin-top: 12px;
  border-top: 1px solid var(--line);
}
strong {
  display: block;
  margin-top: 5px;
  font-size: 14px;
  color: var(--ink);
  font-weight: 600;
}
.trading {
  color: var(--up);
}
p {
  margin: 10px 0 0;
  line-height: 1.65;
}
@media (max-width: 1000px) {
  .values {
    grid-template-columns: 1fr 1fr;
  }
}
@media (max-width: 560px) {
  .values {
    display: flex;
    flex-direction: column;
    gap: 7px;
  }
  .values > div {
    display: flex;
    align-items: center;
    justify-content: space-between;
    flex-wrap: wrap;
    gap: 4px;
  }
  strong {
    margin: 0;
    font-size: 13px;
  }
  .el-select {
    width: 100%;
  }
  label {
    flex: 1;
  }
  label input {
    width: 100%;
  }
}
</style>
