import { graphic, init, use, type ComposeOption, type ECharts } from 'echarts/core'
import { LineChart, BarChart, type LineSeriesOption, type BarSeriesOption } from 'echarts/charts'
import {
  GridComponent,
  TooltipComponent,
  type GridComponentOption,
  type TooltipComponentOption,
} from 'echarts/components'
import { SVGRenderer } from 'echarts/renderers'
import { onBeforeUnmount, onMounted, watch, type Ref } from 'vue'
import type { TrendPoint } from '../types'
import { money } from '../format'

use([LineChart, BarChart, GridComponent, TooltipComponent, SVGRenderer])

type Option = ComposeOption<
  LineSeriesOption | BarSeriesOption | GridComponentOption | TooltipComponentOption
>
const axisAmount = new Intl.NumberFormat('zh-CN', { notation: 'compact', maximumSignificantDigits: 6 })

export function pointText(point: TrendPoint, runtime = false) {
  return [
    point.date + (runtime ? ' · 原始最小单位' : ' · 人民币'),
    (runtime ? '余额　' : '权益　') + money(point.equity),
    (runtime ? '变动　' : '盈亏　') + money(point.pnl, true),
  ].join('\n')
}

function options(points: readonly TrendPoint[], bars: boolean, runtime: boolean): Option {
  // Only the chart coordinates are floating point. Tooltips use exact API strings.
  const series: LineSeriesOption | BarSeriesOption = bars
    ? {
        type: 'bar',
        barMaxWidth: 44,
        barWidth: '64%',
        data: points.map((p) => ({
          value: Number(p.pnl),
          itemStyle: { color: Number(p.pnl) < 0 ? '#d64b5d' : '#12a68e' },
        })),
      }
    : {
        type: 'line',
        data: points.map((p) => Number(p.equity)),
        smooth: 0.26,
        smoothMonotone: 'x',
        symbol: 'circle',
        symbolSize: (_, p) => (p.dataIndex === points.length - 1 ? 9 : 0),
        lineStyle: { width: 2.6, color: '#356afa' },
        itemStyle: { color: '#356afa', borderColor: '#fff', borderWidth: 2 },
        areaStyle: {
          color: new graphic.LinearGradient(0, 0, 0, 1, [
            { offset: 0, color: 'rgba(53,106,250,.32)' },
            { offset: 1, color: 'rgba(53,106,250,.015)' },
          ]),
        },
      }

  return {
    animation: false,
    grid: {
      left: 4,
      right: 12,
      top: 16,
      bottom: 8,
      outerBoundsMode: 'same',
      outerBoundsContain: 'axisLabel',
    },
    tooltip: {
      trigger: 'axis',
      renderMode: 'richText',
      confine: true,
      transitionDuration: 0,
      backgroundColor: '#fff',
      borderColor: '#e5eaf2',
      textStyle: { color: '#152443', fontSize: 13, lineHeight: 22 },
      formatter: (params) => {
        const param = Array.isArray(params) ? params[0] : params
        const point = param && points[param.dataIndex]
        return point ? pointText(point, runtime) : ''
      },
    },
    xAxis: {
      type: 'category',
      boundaryGap: bars,
      data: points.map((p) => p.date),
      axisTick: { show: false },
      axisLine: { show: false },
      axisLabel: {
        color: '#62748d',
        formatter: (value) => value.slice(5).replace('-', '/'),
        hideOverlap: true,
        margin: 15,
        showMinLabel: true,
        showMaxLabel: true,
        interval: Math.max(0, Math.floor(points.length / 6) - 1),
      },
    },
    yAxis: {
      type: 'value',
      scale: !bars,
      splitNumber: 5,
      axisLabel: { color: '#62748d', formatter: (value) => axisAmount.format(value), margin: 10 },
      splitLine: { lineStyle: { color: '#e5eaf2', type: 'dashed' } },
    },
    series: [series],
  }
}

export function useTrendChart(
  target: Readonly<Ref<HTMLElement | null>>,
  points: () => readonly TrendPoint[],
  bars: () => boolean,
  runtime: () => boolean = () => false,
) {
  let chart: ECharts | undefined
  let observer: ResizeObserver | undefined

  function draw() {
    if (!chart) return
    if (!points().length) chart.clear()
    else chart.setOption(options(points(), bars(), runtime()), { notMerge: true })
  }

  function resize() {
    if (!target.value?.clientWidth || !target.value.clientHeight) return
    if (chart) chart.resize()
    else {
      chart = init(target.value, undefined, { renderer: 'svg' })
      draw()
    }
  }

  onMounted(() => {
    if (!target.value) return
    resize()
    observer = new ResizeObserver(resize)
    observer.observe(target.value)
  })
  watch([points, bars, runtime], draw, { flush: 'post' })
  onBeforeUnmount(() => {
    observer?.disconnect()
    chart?.dispose()
    chart = undefined
  })

  return (index?: number) =>
    chart?.dispatchAction(
      index === undefined ? { type: 'hideTip' } : { type: 'showTip', seriesIndex: 0, dataIndex: index },
    )
}
