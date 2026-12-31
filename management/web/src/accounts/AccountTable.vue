<script setup lang="ts">
import { computed } from 'vue'
import { VxeTable, VxeColumn } from 'vxe-table'
import { ArrowUpDown, ArrowUp, ArrowDown, ChevronRight } from '@lucide/vue'
import { money, percent, riskPercent, riskHigh } from '../format'
import { statusLabel, type PortfolioRow, type Sort, type PortfolioView } from '../types'

const props = defineProps<{
  view: PortfolioView
  runtime?: boolean
  items: PortfolioRow[]
  selected?: string
  sort: Sort
  dir: string
}>()
const emit = defineEmits<{ select: [row: PortfolioRow]; sort: [key: Sort] }>()
const fields: Record<Sort, string> = {
  name: '账户名称',
  id: '账户编号',
  group: '账户分组',
  status: '账户状态',
  equity: '账户权益',
  pnl: '当日盈亏',
  margin: '占用保证金',
  available: '可用资金',
  risk: '风险度',
  fee: '手续费',
}
const labels = computed(() =>
  props.runtime
    ? {
        ...fields,
        group: '交易分区',
        name: '交易明细',
        id: '交易编号',
        equity: '余额',
        pnl: '余额变动',
        risk: '保证金占比',
        status: '交易段',
      }
    : fields,
)
const columns = computed<Sort[]>(() => {
  if (props.view === 'accounts') return ['name', 'id', 'equity', 'pnl', 'risk', 'status']
  if (props.view === 'risk')
    return ['name', 'id', 'group', 'risk', 'margin', 'equity', 'available', 'status']
  return [
    'name',
    'id',
    'group',
    'equity',
    'pnl',
    'margin',
    'available',
    props.view === 'home' ? 'status' : 'fee',
    'risk',
  ]
})
const textFields = new Set(['name', 'id', 'group', 'status'])
function width(k: Sort) {
  if (props.runtime && ['available', 'equity'].includes(k)) return 190
  if (props.runtime && k === 'risk') return 148
  if (k === 'name') return 132
  if (k === 'id') return props.items.some((r) => r.id.length > 12) ? 174 : 110
  if (k === 'status' && props.items.some((a) => 'status' in a && a.status === '只平仓')) return 149
  if (k === 'status' || k === 'group') return 98
  if (k === 'risk') return 88
  return 120
}
function select({ row }: { row: PortfolioRow }) {
  emit('select', row)
}
function rowClass({ row }: { row: PortfolioRow }) {
  return row.id === props.selected ? 'is-picked' : ''
}
</script>
<template>
  <VxeTable
    class="accounts-grid"
    :data="items"
    :row-config="{ keyField: 'id', isHover: true, height: 37 }"
    :cell-config="{ height: 37, padding: true }"
    :header-cell-config="{ height: 34 }"
    :row-class-name="rowClass"
    :border="false"
    :max-height="view === 'home' ? undefined : 610"
    show-overflow="title"
    empty-text="当前条件下没有账户"
    @cell-click="select"
  >
    <VxeColumn
      v-for="key in columns"
      :key="key"
      :field="key"
      :min-width="width(key)"
      :fixed="key === 'name' ? 'left' : undefined"
      :align="textFields.has(key) ? 'left' : 'right'"
    >
      <template #header>
        <button
          class="sort"
          :class="{ chosen: key === sort }"
          :aria-label="labels[key] + '排序'"
          @click="emit('sort', key)"
        >
          {{ labels[key] }}
          <component
            :is="key !== sort ? ArrowUpDown : dir === 'asc' ? ArrowUp : ArrowDown"
            :size="12"
            aria-hidden="true"
          />
        </button>
      </template>
      <template #default="{ row }">
        <button v-if="key === 'name'" class="acct" @click.stop="emit('select', row)" :title="row.name">
          {{ row.name }}
        </button>
        <span v-else-if="runtime && key === 'status'" class="num">{{ row.term }}</span>
        <span
          v-else-if="key === 'status'"
          class="state"
          :class="{
            warn: ['只读', '只平仓'].includes(row.status),
            negative: ['已冻结', '禁止交易', '已停用', '已销户'].includes(row.status),
          }"
          >{{ statusLabel(row.status) }}</span
        >
        <span v-else-if="key === 'risk'" class="num" :class="{ warn: riskHigh(row.risk) }">{{
          runtime ? percent(row.risk) : riskPercent(row.risk)
        }}</span>
        <span v-else-if="textFields.has(key)" :class="key === 'id' ? 'muted num' : ''">{{
          row[key]
        }}</span>
        <span
          v-else
          class="num"
          :class="
            key === 'pnl'
              ? row.pnl.startsWith('-')
                ? 'negative'
                : /^0(\.0+)?$/.test(row.pnl)
                  ? ''
                  : 'positive'
              : ''
          "
          >{{ money(row[key], key === 'pnl') }}</span
        >
      </template>
    </VxeColumn>
    <VxeColumn width="36" align="center"
      ><template #default><ChevronRight :size="14" class="muted" aria-hidden="true" /></template
    ></VxeColumn>
  </VxeTable>
</template>
<style scoped>
.accounts-grid {
  --vxe-ui-font-family: inherit;
  --vxe-ui-font-color: var(--ink);
  --vxe-ui-table-header-background-color: var(--soft);
  --vxe-ui-table-border-color: var(--line);
  --vxe-ui-table-row-hover-background-color: #f2f7ff;
  --vxe-ui-font-size-default: 13px;
  font-size: 13px;
}
.accounts-grid :deep(.vxe-body--row) {
  cursor: pointer;
}
.accounts-grid :deep(.is-picked .vxe-body--column) {
  background-color: var(--hi);
}
.accounts-grid :deep(.vxe-body--column) {
  box-shadow: inset 0 -1px var(--line);
}
.accounts-grid :deep(.vxe-cell) {
  padding: 0 10px;
}
.accounts-grid :deep(.vxe-cell--title) {
  width: 100%;
}
.accounts-grid :deep(.vxe-cell--wrapper) {
  font: inherit;
}
.sort,
.acct {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  height: 32px;
  color: var(--muted);
  font-size: 12px;
  font-weight: 520;
  max-width: 100%;
}
.acct {
  overflow: hidden;
  white-space: nowrap;
  text-overflow: ellipsis;
  display: block;
  font-weight: 570;
  color: var(--ink);
  font-size: 13px;
}
.chosen,
.acct:hover,
.sort:hover {
  color: var(--accent);
}
.sort:not(.chosen) svg {
  opacity: 0.5;
}
.state {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  color: var(--up);
  font-size: 12px;
}
.state:before {
  content: '';
  width: 6px;
  height: 6px;
  border-radius: 50%;
  background: currentColor;
}
</style>
