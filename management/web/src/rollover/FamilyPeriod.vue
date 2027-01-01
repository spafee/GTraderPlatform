<script setup lang="ts">
import { computed, ref, shallowRef, watch } from 'vue'
import { useRead } from '../useRead'
import { portfolioEndpoint } from './portfolio'
import { decimalLabel } from './ledger'
const props = defineProps<{ day: string }>()
defineEmits<{ close: []; inspect: [day: string] }>()
import { periodAxes as axes, type Options, type Query } from '../reports/model'
import { useSession } from '../session'
import ReportJobs from '../reports/ReportJobs.vue'
const session = useSession()
const mode = ref<'export' | 'jobs'>()
const options = useRead<Options>(computed(() => (mode.value ? '/api/reports/options' : '')))
const fields = {
  net: '扣费净损益',
  change: '较初版变化',
  holdingPnl: '持仓盈亏',
  closePnl: '平仓盈亏',
  fee: '手续费',
  cost: '交易所费用',
  income: '公司收入',
}
type Amounts = Record<keyof typeof fields, string> | null
type Line = {
  day: string
  stream: string
  master: string
  account: string
  counter: string
  market: string
  contract: string
  version: string
  issue: string
  amounts: Amounts
}
type Group = {
  target: string
  currency: string
  missing: number
  corrections: number
  corrected: number
  amounts: Amounts
  lines: Line[]
}
type Report = {
  revision: string
  from: string
  to: string
  group: keyof typeof axes
  days: number
  groups: Group[]
  checks: { day: string; counter: string; differences: number | null; status: string }[]
}
const from = ref(props.day),
  to = ref(props.day),
  axis = ref<keyof typeof axes>('master')
const request = ref('')
const { data, error, refresh } = useRead<Report>(request, false, 20000)
const chosen = shallowRef<Group>()
const search = ref('')
const tab = ref<'groups' | 'checks'>('groups')
const valid = computed(() => !!from.value && !!to.value && from.value <= to.value)
const query = computed(
  () =>
    portfolioEndpoint +
    '/period?' +
    new URLSearchParams({ from: from.value, to: to.value, group: axis.value }),
)
const report = computed(() =>
  request.value === query.value &&
  data.value?.from === from.value &&
  data.value.to === to.value &&
  data.value.group === axis.value
    ? data.value
    : undefined,
)
const source = computed(() => {
  const r = report.value
  if (!r?.revision || !r.days) return undefined
  const query: Query = {
    kind: 'familyPeriod',
    from: r.from,
    to: r.to,
    period: 'day',
    groups: [r.group],
    filters: {},
    detail: false,
  }
  return {
    query,
    result: {
      revision: r.revision,
      total: r.groups.reduce((n, g) => n + 1 + g.lines.length, r.checks.length),
      note: '包括全部分组汇总、账簿明细和柜台核对，不受页面关键词影响。结算或核对结果变化时请重新查询。',
    },
  }
})
const rows = computed(
  () =>
    report.value?.groups.filter((g) =>
      (g.target + ' ' + g.currency).toLowerCase().includes(search.value.trim().toLowerCase()),
    ) ?? [],
)
function run() {
  if (!valid.value) return
  chosen.value = undefined
  if (request.value === query.value) refresh()
  else request.value = query.value
}
watch(query, () => {
  request.value = ''
  chosen.value = undefined
  search.value = ''
})
watch([search, tab], () => {
  chosen.value = undefined
})
</script>
<template>
  <el-dialog :model-value="true" title="跨日结算分析" width="min(1180px,96vw)" @close="$emit('close')">
    <form class="period-controls" @submit.prevent="run">
      <label>起始日 <input type="date" v-model="from" /></label>
      <label>截止日 <input type="date" v-model="to" /></label>
      <label
        >汇总方式
        <select v-model="axis">
          <option v-for="(label, k) in axes" :key="k" :value="k">{{ label }}</option>
        </select></label
      >
      <el-button native-type="submit" type="primary" :disabled="!valid">查询</el-button>
      <template v-if="session.can('report.export')">
        <el-button :disabled="!source" @click="mode = 'export'">导出 Excel</el-button>
        <el-button @click="mode = 'jobs'">任务中心</el-button>
      </template>
    </form>
    <ReportJobs
      v-if="mode && session.can('report.export')"
      :kinds="options.data.value?.kinds || []"
      :source="mode === 'export' ? source : undefined"
      @close="mode = undefined"
    />
    <p class="hint">
      按有组合账簿结算依据的日期核验，最多 366 个自然日、1,000
      条账簿日。扣费净损益为持仓盈亏与平仓盈亏之和减手续费。费用与收入按模拟结算规则计算。
    </p>
    <p v-if="!valid" role="alert">请核对起止日</p>
    <p v-else-if="error" role="alert">{{ error }}</p>
    <p v-else-if="!request" role="status">选择日期范围后查询</p>
    <p v-else-if="!report" role="status">{{ data ? '返回范围不一致，请重新查询' : '正在逐日核验…' }}</p>
    <p v-else-if="!report.days" role="status">该区间没有组合账簿结算依据</p>
    <template v-else>
      <div class="period-controls">
        <el-button :type="tab === 'groups' ? 'primary' : 'default'" @click="tab = 'groups'"
          >盈亏与更正</el-button
        >
        <el-button :type="tab === 'checks' ? 'primary' : 'default'" @click="tab = 'checks'"
          >柜台差异</el-button
        >
        <span>覆盖 {{ report.days }} 个结算日</span>
        <template v-if="tab === 'groups'">
          <input
            v-model="search"
            type="search"
            aria-label="筛选结算分组"
            :placeholder="axes[axis] + '或币种'"
          />
          <template v-if="chosen"
            ><strong>{{ chosen.target || '归属待核' }} · {{ chosen.currency }}</strong
            ><button class="link" @click="chosen = undefined">返回汇总</button></template
          >
        </template>
      </div>
      <template v-if="tab === 'checks'">
        <p>
          按柜台和结算日计数。共 {{ report.checks.length }} 条，{{
            report.checks.filter((c) => c.differences === null).length
          }}
          条缺少有效核对结果。点击日期查看当日账单。
        </p>
        <div class="period-scroll">
          <table aria-label="跨日柜台差异">
            <thead>
              <tr>
                <th>结算日</th>
                <th>柜台账户</th>
                <th>差异项数</th>
                <th>核对状态</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="c in report.checks" :key="c.day + '/' + c.counter">
                <td>
                  <button class="link" @click="$emit('inspect', c.day)">{{ c.day }}</button>
                </td>
                <td>{{ c.counter }}</td>
                <td>{{ c.differences ?? '不可用' }}</td>
                <td>{{ c.status }}</td>
              </tr>
            </tbody>
          </table>
        </div>
      </template>
      <template v-else>
        <p>
          每个账簿日只计最新核验版，更正次数按账簿逐版统计。较初版变化为最新与初版扣费净损益之差。存在未核验账簿时整组金额不可用。
        </p>
        <div class="period-scroll">
          <table v-if="!chosen" aria-label="跨日盈亏汇总">
            <thead>
              <tr>
                <th>{{ axes[axis] }}</th>
                <th>币种</th>
                <th>账簿日</th>
                <th>未核验</th>
                <th>已更正账簿日</th>
                <th>更正次数</th>
                <th v-for="label in fields" :key="label">{{ label }}</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="g in rows" :key="g.target + '/' + g.currency">
                <td>
                  <button class="link" @click="chosen = g">{{ g.target || '归属待核' }}</button>
                </td>
                <td>{{ g.currency }}</td>
                <td>{{ g.lines.length }}</td>
                <td :class="{ warn: g.missing }">{{ g.missing }}</td>
                <td>{{ g.corrected }}</td>
                <td>{{ g.corrections }}</td>
                <td v-for="(_, k) in fields" :key="k">{{ decimalLabel(g.amounts?.[k]) }}</td>
              </tr>
            </tbody>
          </table>
          <table v-else aria-label="跨日账簿明细">
            <thead>
              <tr>
                <th>结算日</th>
                <th>主账户</th>
                <th>交易账户</th>
                <th>柜台</th>
                <th>交易所 / 合约</th>
                <th>账簿 / 版本</th>
                <th v-for="label in fields" :key="label">{{ label }}</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="l in chosen.lines" :key="l.day + '/' + l.stream">
                <td>
                  <button class="link" @click="$emit('inspect', l.day)">{{ l.day }}</button>
                </td>
                <td>{{ l.master || '—' }}</td>
                <td>{{ l.account }}</td>
                <td>{{ l.counter || '—' }}</td>
                <td>{{ l.market }} / {{ l.contract }}</td>
                <td>{{ l.stream }} · {{ l.version || '—' }} {{ l.issue }}</td>
                <td v-for="(_, k) in fields" :key="k">{{ decimalLabel(l.amounts?.[k]) }}</td>
              </tr>
            </tbody>
          </table>
        </div>
      </template>
    </template>
  </el-dialog>
</template>
<style scoped>
.period-controls {
  display: flex;
  flex-wrap: wrap;
  gap: 10px;
  align-items: center;
}
.period-controls input,
.period-controls select {
  border: 1px solid var(--line);
  border-radius: 5px;
  padding: 6px;
  background: var(--panel);
  color: inherit;
}
.period-scroll {
  overflow: auto;
  max-height: 45vh;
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
</style>
