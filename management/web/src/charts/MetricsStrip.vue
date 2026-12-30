<script setup lang="ts">
import { computed, useId } from 'vue'
import { ChartPie, LockKeyhole, TrendingUp, Wallet } from '@lucide/vue'
import Decimal from 'decimal.js'
import { money, percent, riskPercent } from '../format'
import type { Summary, TrendPoint } from '../types'

const props = defineProps<{ runtime?: boolean; summary: Summary; trend: readonly TrendPoint[] }>()
const id = useId()

// These normalized coordinates are visual only. Readouts use the original amounts.
function spark(values: (string | undefined)[]) {
  if (values.length < 2 || values.some((v) => v == null)) return ''
  const points = values.map(Number)
  const min = Math.min(...points)
  const span = Math.max(...points) - min
  return points
    .map((v, i) => {
      const x = (98 * i) / (points.length - 1) + 1
      const y = span ? 28 - ((v - min) / span) * 26 : 15
      return (i ? 'L' : 'M') + x.toFixed(1) + ',' + y.toFixed(1)
    })
    .join('')
}

const cards = computed(() => {
  const { summary: s, trend } = props
  const prior = trend.at(-2)
  const share = new Decimal(s.equity).gt(0)
    ? percent(new Decimal(s.available).div(s.equity).times(100).toFixed(2))
    : '—'
  const items = [
    {
      key: 'equity',
      title: props.runtime ? '账户余额合计' : '账户总权益',
      icon: Wallet,
      color: '#356afa',
      note: props.runtime ? '上段余额' : '上日权益',
      value: money(prior?.equity ?? null),
    },
    {
      key: 'pnl',
      title: props.runtime ? '本段余额变动' : '当日盈亏',
      icon: TrendingUp,
      color: '#13aa99',
      note: '手续费',
      value: money(s.fee),
    },
    {
      key: 'margin',
      title: '占用保证金',
      icon: LockKeyhole,
      color: '#f49a35',
      note: props.runtime ? '保证金占比' : '风险度',
      value: props.runtime ? percent(s.risk) : riskPercent(s.risk),
    },
    {
      key: 'available',
      title: '可用资金',
      icon: ChartPie,
      color: '#886cf2',
      note: props.runtime ? '余额占比' : '权益占比',
      value: share,
    },
  ] as const
  return items.map((item) => ({
    ...item,
    amount: money(s[item.key], item.key === 'pnl'),
    direction: item.key === 'pnl' ? Decimal.sign(s.pnl) : 0,
    path: spark(trend.map((point) => point[item.key])),
    gradient: id + '-' + item.key,
  }))
})
</script>

<template>
  <section class="metrics-strip" :aria-label="runtime ? '资金摘要，原始最小单位' : '资金摘要，人民币元'">
    <article
      v-for="card in cards"
      :key="card.key"
      class="metric-card panel"
      :style="{ '--tone': card.color }"
    >
      <h3 class="metric-title">
        {{ card.title }}
        <span class="badge-icon"><component :is="card.icon" :size="15" aria-hidden="true" /></span>
      </h3>
      <strong
        class="num amount"
        :class="{ raw: runtime, up: card.direction > 0, down: card.direction < 0 }"
      >
        {{ card.amount }}
      </strong>
      <div class="metric-footer">
        <span
          >{{ card.note }} <span class="num">{{ card.value }}</span></span
        >
        <svg
          v-if="card.path"
          class="spark"
          viewBox="0 0 100 30"
          preserveAspectRatio="none"
          aria-hidden="true"
        >
          <defs>
            <linearGradient :id="card.gradient" x1="0" y1="0" x2="0" y2="1">
              <stop stop-color="currentColor" stop-opacity=".23" />
              <stop offset="1" stop-color="currentColor" stop-opacity="0" />
            </linearGradient>
          </defs>
          <path :d="card.path + 'V30H1Z'" :fill="'url(#' + card.gradient + ')'" />
          <path
            :d="card.path"
            fill="none"
            stroke="currentColor"
            stroke-width="1.5"
            stroke-linejoin="round"
          />
        </svg>
      </div>
    </article>
  </section>
</template>

<style scoped>
.metrics-strip {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: var(--gap, 18px);
}
.metric-card {
  min-width: 0;
  padding: 15px 18px 12px;
  container-type: inline-size;
}
.metric-title,
.metric-footer {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 6px;
}
.metric-title {
  margin: 0;
  font-size: 13px;
  color: var(--text);
  font-weight: 500;
}
.badge-icon {
  height: 25px;
  width: 25px;
  display: grid;
  place-items: center;
  border-radius: 7px;
  color: var(--tone);
  background: color-mix(in srgb, var(--tone) 10%, white);
}
.amount {
  display: block;
  margin: 7px 0 3px;
  overflow-wrap: anywhere;
  font-size: clamp(17px, 10cqi, 28px);
  line-height: 1.3;
  font-weight: 650;
  letter-spacing: -0.03em;
  font-variant-numeric: tabular-nums;
}
.amount.raw {
  font-size: clamp(13px, 6.6cqi, 25px);
}
.up {
  color: var(--up, #00876c);
}
.down {
  color: var(--down, #d64b5d);
}
.metric-footer {
  color: var(--muted);
  font-size: 12px;
  min-height: 29px;
  overflow-wrap: anywhere;
}
.spark {
  width: 36%;
  height: 29px;
  color: var(--tone);
}
@container (max-width: 218px) {
  .spark {
    display: none;
  }
}
@media (max-width: 980px) {
  .metrics-strip {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
}
@media (max-width: 600px) {
  .metrics-strip {
    gap: 8px;
  }
  .metric-card {
    padding: 12px;
  }
  .badge-icon {
    display: none;
  }
  .metric-footer {
    min-height: 18px;
  }
}
</style>
