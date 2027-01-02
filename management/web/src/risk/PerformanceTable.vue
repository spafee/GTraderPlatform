<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { by, totals, type Performance, type Axis } from './performance'
import { useSession } from '../session'
import { useRead } from '../useRead'
import ReportJobs from '../reports/ReportJobs.vue'
import type { Options, Query } from '../reports/model'
const props = defineProps<{
  rows: Performance[]
  currency: string
  master: string
  pin: string
  day: string
}>()
const session = useSession()
const exporting = ref(false)
const options = useRead<Options>(computed(() => (exporting.value ? '/api/reports/options' : '')))

defineEmits<{ inspect: [row: Performance] }>()
const axis = ref<Axis>('trader'),
  focus = ref(''),
  find = ref(''),
  page = ref(1)
const summary = computed(() => totals(props.rows, axis.value))
const source = computed(() => {
  const query: Query = {
    kind: 'deskPerformance',
    from: props.day,
    to: props.day,
    period: 'day',
    filters: { master: props.master, currency: props.currency },
    groups: [axis.value],
    detail: false,
  }
  return {
    query,
    result: {
      total: props.rows.length + summary.value.length,
      revision: props.pin,
      note: '导出当前币种全部分组和成交明细，不受关键词影响。快照变化时请返回主账户刷新。',
    },
  }
})
const matches = computed(() =>
  summary.value.filter((g) => g.name.toLowerCase().includes(find.value.trim().toLowerCase())),
)
const chosen = computed(() => matches.value.find((g) => g.name === focus.value))
const size = 20
const count = computed(() => chosen.value?.items.length ?? matches.value.length)
const start = computed(() => (page.value - 1) * size)
const overviewPage = ref(1)
watch([axis, find, () => props.rows], () => {
  focus.value = ''
  page.value = 1
  overviewPage.value = 1
})
function back() {
  focus.value = ''
  page.value = overviewPage.value
}
function choose(name: string) {
  overviewPage.value = page.value
  focus.value = name
  page.value = 1
}
</script>
<template>
  <details>
    <summary>交易员业绩与柜台成交 · {{ currency }}</summary>
    <p class="footnote">
      按本模拟账簿全部已成交委托统计。盈亏归平仓交易员，净额扣除开平仓成交手续费，不含盯市和浮盈亏。柜台实收成本未知。
    </p>
    <p v-if="!rows.length">当前币种尚无成交。</p>
    <template v-else>
      <div class="strip">
        <label
          >按
          <select v-model="axis" class="field" aria-label="业绩分组">
            <option v-for="(label, k) in by" :key="k" :value="k">{{ label }}</option>
          </select>
          汇总</label
        >
        <input
          v-model="find"
          type="search"
          class="field"
          aria-label="筛选业绩分组"
          :placeholder="'搜索' + by[axis]"
        />
        <template v-if="chosen"
          ><button class="link" @click="back">返回汇总</button
          ><strong>{{ chosen.name }}</strong></template
        >
        <span class="grow" /><span>{{ count }} 条</span>
        <el-button v-if="session.can('report.export') && pin" @click="exporting = true"
          >导出业绩</el-button
        >
        <template v-if="count > size"
          ><button class="link" :disabled="page === 1" @click="page--">上一页</button>{{ page }} /
          {{ Math.ceil(count / size)
          }}<button class="link" :disabled="start + size >= count" @click="page++">
            下一页
          </button></template
        >
      </div>
      <p v-if="!count" role="status">没有匹配的分组</p>
      <div v-else class="scroll">
        <table v-if="!chosen" aria-label="成交业绩汇总">
          <thead>
            <tr>
              <th>{{ by[axis] }}</th>
              <th>成交委托笔数</th>
              <th>成交手数</th>
              <th>平仓手数</th>
              <th>平仓盈亏</th>
              <th>成交手续费</th>
              <th>扣费净额 ↓</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="g in matches.slice(start, start + size)" :key="g.name">
              <td>
                <button class="link" @click="choose(g.name)">{{ g.name }}</button>
              </td>
              <td>{{ g.lines }}</td>
              <td>{{ g.executed }}</td>
              <td>{{ g.closed }}</td>
              <td>{{ g.realized }}</td>
              <td>{{ g.fee }}</td>
              <td :class="{ negative: g.net.startsWith('-') }">{{ g.net }}</td>
            </tr>
          </tbody>
        </table>
        <table v-else aria-label="业绩分项">
          <thead>
            <tr>
              <th>交易账户</th>
              <th>交易员</th>
              <th>市场 / 品种</th>
              <th>合约</th>
              <th>柜台账户</th>
              <th>成交手数</th>
              <th>平仓盈亏</th>
              <th>成交手续费</th>
              <th>扣费净额</th>
              <th>核对</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="(r, i) in chosen.items.slice(start, start + size)" :key="i">
              <td>{{ r.account }}</td>
              <td>{{ r.trader }}</td>
              <td>{{ r.market || '—' }} / {{ r.product || '—' }}</td>
              <td>{{ r.contract }}</td>
              <td>{{ r.counter }} · v{{ r.counterVersion }}</td>
              <td>{{ r.executed }}</td>
              <td>{{ r.realized }}</td>
              <td>{{ r.fee }}</td>
              <td :class="{ negative: r.net.startsWith('-') }">{{ r.net }}</td>
              <td><button class="link" @click="$emit('inspect', r)">成交委托</button></td>
            </tr>
          </tbody>
        </table>
      </div>
    </template>
  </details>
  <ReportJobs
    v-if="exporting"
    :kinds="options.data.value?.kinds || []"
    :source="source"
    @close="exporting = false"
  />
</template>
<style scoped>
summary {
  cursor: pointer;
  font-weight: 600;
  padding: 10px 0;
}
.scroll {
  max-height: 32vh;
  overflow: auto;
}
th,
td {
  white-space: nowrap;
  text-align: right;
  font-variant-numeric: tabular-nums;
}
th:first-child,
td:first-child {
  text-align: left;
}
.field {
  width: 132px;
}
</style>
