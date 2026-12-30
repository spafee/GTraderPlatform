<script setup lang="ts">
import { computed, shallowRef, useTemplateRef, watch } from 'vue'
import type { TrendPoint } from '../types'
import { pointText, useTrendChart } from './trendChart'

const props = defineProps<{
  runtime?: boolean
  trend: readonly TrendPoint[]
  days: number
  stats?: boolean
}>()
const emit = defineEmits<{ range: [days: 7 | 30 | 90] }>()
const ranges = [7, 30, 90] as const
const profit = defineModel<boolean>('profit', { default: false })
const bars = computed(() => props.stats && profit.value)
const delta = computed(() => (props.runtime ? '余额变动' : '每日盈亏'))
const balance = computed(() => (props.runtime ? '余额趋势' : '权益趋势'))
const heading = computed(() => (bars.value ? delta.value : balance.value))
const selected = shallowRef(0)
const readout = computed(() => {
  const point = props.trend[selected.value]
  return point ? pointText(point, props.runtime) : ''
})
const container = useTemplateRef('plot')
const showPoint = useTrendChart(
  container,
  () => props.trend,
  () => !!bars.value,
  () => !!props.runtime,
)
watch(
  () => props.trend,
  (points) => {
    selected.value = Math.max(points.length - 1, 0)
  },
  { immediate: true },
)

function move(event: KeyboardEvent) {
  const end = props.trend.length - 1
  if (end < 0) return
  switch (event.key) {
    case 'ArrowLeft':
    case 'ArrowDown':
      selected.value = Math.max(0, selected.value - 1)
      break
    case 'ArrowRight':
    case 'ArrowUp':
      selected.value = Math.min(end, selected.value + 1)
      break
    case 'Home':
      selected.value = 0
      break
    case 'End':
      selected.value = end
      break
    default:
      return
  }
  event.preventDefault()
  showPoint(selected.value)
}
</script>

<template>
  <section class="panel trend-panel" :aria-label="heading">
    <div class="phead trend-header">
      <div v-if="stats" class="choice" role="group" aria-label="统计指标">
        <button type="button" :aria-pressed="!profit" @click="profit = false">{{ balance }}</button>
        <button type="button" :aria-pressed="profit" @click="profit = true">{{ delta }}</button>
      </div>
      <h2 v-else>{{ balance }}</h2>
      <div class="period">
        <small>{{ runtime ? '原始最小单位' : '人民币' }}</small>
        <div class="choice" role="group" :aria-label="runtime ? '交易段范围' : '交易日范围'">
          <button
            v-for="n in ranges"
            :key="n"
            type="button"
            :aria-pressed="n === days"
            @click="emit('range', n)"
          >
            {{ n }}{{ runtime ? '段' : '日' }}
          </button>
        </div>
      </div>
    </div>
    <div v-if="!trend.length" class="trend-plot empty" role="status">暂无趋势数据</div>
    <div
      v-show="trend.length"
      ref="plot"
      class="trend-plot"
      role="slider"
      tabindex="0"
      :aria-label="heading + '，用左右方向键查看各期数据'"
      :aria-valuenow="selected"
      :aria-valuemin="0"
      :aria-valuemax="Math.max(0, trend.length - 1)"
      :aria-valuetext="readout"
      @keydown="move"
      @focus="showPoint(selected)"
      @blur="showPoint()"
    />
  </section>
</template>

<style scoped>
.trend-panel {
  min-width: 0;
  container-type: inline-size;
}
.trend-header {
  flex-wrap: wrap;
}
.period,
.choice {
  display: flex;
  align-items: center;
}
.period {
  gap: 10px;
}
.period small,
.empty {
  color: var(--muted);
  font-size: 12px;
}
.choice {
  gap: 2px;
  padding: 3px;
  border-radius: 7px;
  background: var(--soft, #f6f8fc);
}
.choice button {
  border: 0;
  border-radius: 5px;
  background: transparent;
  color: var(--text);
  min-height: 26px;
  padding: 0 10px;
  cursor: pointer;
  white-space: nowrap;
  font-size: 12px;
}
.choice button:hover {
  color: var(--accent);
}
.choice [aria-pressed='true'] {
  color: var(--accent);
  background: white;
  box-shadow: 0 1px 4px #141e3f14;
  font-weight: 600;
}
.trend-plot {
  height: 242px;
  margin: 4px var(--pad, 20px) 12px;
}
.trend-plot:focus-visible {
  outline: 2px solid var(--accent);
  outline-offset: 2px;
}
.empty {
  display: grid;
  place-items: center;
}
@media (min-width: 1600px) {
  .trend-plot {
    height: 280px;
  }
}
@container (max-width: 480px) {
  .period small {
    display: none;
  }
  .choice button {
    padding: 0 6px;
    min-height: 30px;
  }
  .trend-plot {
    height: 212px;
    margin-inline: 10px;
  }
}
</style>
