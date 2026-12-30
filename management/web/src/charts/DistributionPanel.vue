<script setup lang="ts">
import { computed } from 'vue'
import Decimal from 'decimal.js'
import { groups as groupOrder, type Account, type GroupSummary } from '../types'
import { money } from '../format'

const props = defineProps<{
  groups: readonly GroupSummary[]
  runtime?: boolean
  stats?: boolean
  items?: readonly Pick<Account, 'id' | 'name' | 'equity' | 'group'>[]
}>()
const emit = defineEmits<{ select: [group: string]; account: [id: string] }>()
const colors = ['#356afa', '#22b5a2', '#8e77f6', '#f5af55']
const accountCount = computed(() => props.groups.reduce((n, group) => n + group.count, 0))

const heading = computed(() => {
  if (props.runtime) return (props.items?.length ?? 0) < accountCount.value ? '本页账户余额' : '账户余额'
  if (!props.items) return props.stats ? '分组权益' : '权益分布'
  return props.items.length < accountCount.value ? '本页账户权益' : '账户权益'
})

const breakdown = computed(() => {
  const entries = props.items
    ? [...props.items].sort((a, b) => new Decimal(b.equity).cmp(a.equity))
    : [...props.groups].sort((a, b) => groupIndex(a.group) - groupIndex(b.group))
  const amounts = entries.map((g) => new Decimal(g.equity))
  const total = amounts.reduce((sum, v) => sum.plus(v), new Decimal(0))
  const max = Decimal.max(0, ...amounts)
  // Negative or zero totals have no meaningful circle representation.
  const donut = !props.stats && !props.items && total.gt(0) && amounts.every((v) => v.gte(0))
  let offset = 0
  const items = entries.map((g, i) => {
    const value = amounts[i]!
    const percent = donut ? value.div(total).times(100) : null
    const length = percent?.toNumber() ?? 0
    const gap = length < 100 ? Math.min(0.8, length / 3) : 0
    const item = {
      key: 'id' in g ? g.id : g.group,
      labelName: 'name' in g ? g.name : g.group,
      color: groupColor(g.group),
      equity: g.equity,
      label: percent ? percent.toFixed(1) + '%' : money(g.equity),
      offset: -offset,
      segment: length - gap + ' 100',
      width: max.gt(0) && value.gt(0) ? value.div(max).times(100).toNumber() : 0,
    }
    offset += length
    return item
  })
  return { items, donut }
})

function groupIndex(name: string) {
  const index = groupOrder.findIndex((group) => group === name)
  return index < 0 ? groupOrder.length : index
}

function groupColor(name: string) {
  const original = colors[groupIndex(name)]
  if (original) return original
  // A named group keeps the same hue across sorting, paging and drill-down.
  let hue = 0
  for (const char of name) hue = (hue * 31 + char.codePointAt(0)! * 137) % 360
  return 'hsl(' + hue + ' 63% 48%)'
}

function select(key: string) {
  if (props.items) emit('account', key)
  else emit('select', key)
}
</script>

<template>
  <section class="panel distribution" :aria-label="heading">
    <div class="phead">
      <h2>{{ heading }}</h2>
      <small>{{ runtime ? '原始最小单位' : breakdown.donut ? '按账户组' : '人民币' }}</small>
    </div>
    <div v-if="!breakdown.items.length" class="empty" role="status">暂无权益数据</div>
    <div v-else class="distribution-body" :class="{ donut: breakdown.donut }">
      <div v-if="breakdown.donut" class="group-ring">
        <svg viewBox="0 0 120 120" aria-hidden="true">
          <g transform="rotate(-90 60 60)" fill="none" stroke-width="16">
            <circle
              v-for="item in breakdown.items"
              :key="item.key"
              cx="60"
              cy="60"
              r="50"
              pathLength="100"
              :stroke="item.color"
              :stroke-dasharray="item.segment"
              :stroke-dashoffset="item.offset"
            />
          </g>
        </svg>
        <div class="count">
          <strong class="num">{{ accountCount }}</strong><small>总账户数</small>
        </div>
      </div>
      <div class="group-legend" :class="{ accountRows: !!items }">
        <button
          v-for="item in breakdown.items"
          :key="item.key"
          type="button"
          class="entry"
          :style="{ '--tone': item.color }"
          :title="item.labelName + ' · ' + money(item.equity) + (runtime ? ' 原始最小单位' : ' 元')"
          @click="select(item.key)"
        >
          <span class="entry-title">
            <span class="entry-name">{{ item.labelName }}</span>
            <strong class="num">{{ item.label }}</strong>
          </span>
          <span v-if="!breakdown.donut" class="track"
            ><span :style="{ width: item.width + '%' }"
          /></span>
        </button>
      </div>
    </div>
  </section>
</template>

<style scoped>
.distribution {
  display: flex;
  flex-direction: column;
  min-width: 0;
}
.distribution-body,
.empty {
  flex: 1;
  display: flex;
  flex-direction: column;
  align-items: center;
  padding: 0 var(--pad, 20px) 18px;
  justify-content: space-evenly;
  gap: 10px;
}
.empty,
small {
  font-size: 12px;
  color: var(--muted);
}
.group-ring {
  position: relative;
  width: 148px;
  margin: auto;
}
.group-ring svg {
  display: block;
  width: 100%;
}
.count {
  position: absolute;
  inset: 0;
  display: grid;
  justify-items: center;
  align-content: center;
}
.count strong {
  font-weight: 650;
  font-size: 26px;
}
.group-legend {
  display: grid;
  gap: 16px;
  width: 100%;
  align-content: space-evenly;
  max-height: 240px;
  overflow-y: auto;
  flex: 1;
}
.accountRows {
  overflow-y: auto;
  max-height: 240px;
  align-content: start;
  padding: 0 4px;
}
.donut .group-legend {
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 4px 16px;
  max-height: 120px;
  flex: none;
}
.entry {
  border: none;
  background: transparent;
  color: var(--text);
  cursor: pointer;
  display: block;
  padding: 2px 0;
  min-height: 28px;
  min-width: 0;
  font-size: 13px;
}
.entry:hover .entry-name,
.entry:focus-visible .entry-name {
  color: var(--accent);
  text-decoration: underline;
}
.entry-title {
  display: flex;
  justify-content: space-between;
  gap: 4px;
  align-items: center;
}
.entry-title strong {
  color: var(--ink);
  font-size: 14px;
  font-weight: 600;
}
.donut .entry-title strong {
  font-size: 13px;
}
.donut .entry-name {
  font-size: 12px;
}
.entry-name {
  display: flex;
  align-items: center;
  gap: 6px;
  white-space: normal;
  overflow-wrap: anywhere;
  text-align: left;
}
.donut .entry-name::before {
  content: '';
  flex-shrink: 0;
  width: 7px;
  height: 7px;
  border-radius: 50%;
  background: var(--tone);
}
.track,
.track span {
  display: block;
  border-radius: 4px;
  height: 8px;
}
.track {
  background: var(--line);
  margin-top: 9px;
}
.track span {
  background: var(--tone);
}
@media (min-width: 1600px) {
  .group-ring {
    width: 174px;
  }
}
@media (max-width: 960px) {
  .donut {
    flex-direction: row;
    gap: 22px;
  }
  .donut .group-legend {
    flex: 1;
  }
}
@media (max-width: 550px) {
  .group-ring {
    width: 112px;
  }
  .donut .group-legend {
    grid-template-columns: 1fr;
  }
}
</style>
