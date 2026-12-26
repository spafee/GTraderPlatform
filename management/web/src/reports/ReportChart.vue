<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, shallowRef, useTemplateRef, watch } from 'vue'
import { init, use, type ECharts, type ComposeOption } from 'echarts/core'
import { BarChart, LineChart, type BarSeriesOption, type LineSeriesOption } from 'echarts/charts'
import {
  GridComponent,
  TooltipComponent,
  type GridComponentOption,
  type TooltipComponentOption,
} from 'echarts/components'
import { SVGRenderer } from 'echarts/renderers'
import { format } from '../ledger/model'

use([BarChart, LineChart, GridComponent, TooltipComponent, SVGRenderer])
type Options = ComposeOption<
  BarSeriesOption | LineSeriesOption | GridComponentOption | TooltipComponentOption
>
type Point = { label: string; axisLabel: string; value: string }
const props = defineProps<{ label: string; points: Point[]; line: boolean }>()
const box = useTemplateRef('plot')
const index = shallowRef(0)
let chart: ECharts | undefined
let observer: ResizeObserver | undefined
const compact = new Intl.NumberFormat('zh-CN', { notation: 'compact', maximumSignificantDigits: 5 })
function readout(i: number) {
  const p = props.points[i]
  return p ? [p.label, props.label, p.value ? format(p.value) : '不可用'].join(' · ') : ''
}
// Only SVG coordinates are converted to numbers. A missing observation is a
// gap in the series. All labels read from the original decimal strings.
const coordinates = computed(() =>
  props.points.map((point) => {
    const n = Number(point.value)
    return /^-?\d+(\.\d+)?$/.test(point.value) && Number.isFinite(n) ? n : null
  }),
)
const hasValues = computed(() => coordinates.value.some((v) => v !== null))
function draw() {
  index.value = Math.max(0, props.points.length - 1)
  if (!chart) return
  if (!hasValues.value) {
    chart.clear()
    return
  }
  const values = coordinates.value
  const series: BarSeriesOption | LineSeriesOption = props.line
    ? {
        type: 'line',
        connectNulls: false,
        data: values.map((v) => v ?? '-'),
        lineStyle: { color: '#2563eb', width: 2.5 },
        symbolSize: 6,
        itemStyle: { color: '#2563eb' },
        areaStyle: { color: 'rgba(37,99,235,.10)' },
      }
    : {
        type: 'bar',
        barMaxWidth: 48,
        data: values.map((v) =>
          v === null
            ? '-'
            : { value: v, itemStyle: { color: v < 0 ? '#cb4055' : '#356afa', borderRadius: 3 } },
        ),
      }
  const option: Options = {
    animation: false,
    grid: {
      left: 6,
      right: 8,
      top: 14,
      bottom: 6,
      outerBoundsMode: 'same',
      outerBoundsContain: 'axisLabel',
    },
    tooltip: {
      trigger: 'axis',
      renderMode: 'richText',
      confine: true,
      transitionDuration: 0,
      formatter: (params) => {
        const first = Array.isArray(params) ? params[0] : params
        return first ? readout(first.dataIndex) : ''
      },
    },
    xAxis: {
      type: 'category',
      data: props.points.map((p) => p.axisLabel),
      boundaryGap: !props.line,
      axisTick: { show: false },
      axisLine: { show: false },
      axisLabel: {
        hideOverlap: true,
        overflow: 'truncate',
        width: 112,
        lineHeight: 15,
        color: '#62738e',
        interval: Math.max(0, Math.ceil(values.length / 6) - 1),
      },
    },
    yAxis: {
      type: 'value',
      scale: props.line,
      splitNumber: 4,
      axisLabel: { formatter: (v) => compact.format(v), color: '#62738e' },
      splitLine: { lineStyle: { type: 'dashed', color: '#e2e8f2' } },
    },
    series: [series],
  }
  chart.setOption(option, { notMerge: true })
}
function resize() {
  if (!box.value?.clientWidth || !box.value.clientHeight) return
  if (chart) chart.resize()
  else {
    chart = init(box.value, undefined, { renderer: 'svg' })
    draw()
  }
}
function move(event: KeyboardEvent) {
  if (!props.points.length) return
  switch (event.key) {
    case 'ArrowLeft':
      index.value = Math.max(0, index.value - 1)
      break
    case 'ArrowRight':
      index.value = Math.min(index.value + 1, props.points.length - 1)
      break
    case 'Home':
      index.value = 0
      break
    case 'End':
      index.value = props.points.length - 1
      break
    default:
      return
  }
  event.preventDefault()
  chart?.dispatchAction({ type: 'showTip', seriesIndex: 0, dataIndex: index.value })
}
watch([() => props.points, () => props.line, () => props.label], draw, { flush: 'post' })
onMounted(() => {
  resize()
  if (typeof ResizeObserver !== 'undefined' && box.value) {
    observer = new ResizeObserver(resize)
    observer.observe(box.value)
  }
})
onBeforeUnmount(() => {
  observer?.disconnect()
  chart?.dispose()
})
</script>
<template>
  <div class="chart">
    <div
      ref="plot"
      v-show="hasValues"
      class="plot"
      role="img"
      :tabindex="hasValues ? 0 : -1"
      :aria-label="label + '，左右方向键查看各组数值'"
      @keydown="move"
    />
    <p class="readout" aria-live="polite">{{ hasValues ? readout(index) : '当前指标没有可用数值' }}</p>
  </div>
</template>
<style scoped>
.chart {
  padding: 0 var(--pad) 12px;
  min-width: 0;
}
.plot {
  height: 212px;
  width: 100%;
}
.readout {
  font-size: 12px;
  color: var(--muted);
  text-align: center;
  margin-top: 6px;
  overflow-wrap: anywhere;
}
@media (max-width: 600px) {
  .plot {
    height: 170px;
  }
}
</style>
