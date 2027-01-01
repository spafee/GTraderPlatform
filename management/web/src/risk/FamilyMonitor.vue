<script setup lang="ts">
import PerformanceTable from './PerformanceTable.vue'
import { computed, shallowRef, watch } from 'vue'
import { useRead } from '../useRead'
import { timestamp } from '../format'
import TradingBook from '../mandates/TradingBook.vue'
const props = defineProps<{ master: string; currency: string; day: string }>()
defineEmits<{ close: [] }>()
import { classify, filters, type Monitor, type Filter, type Bucket } from './familyAlerts'
const path = computed(
  () =>
    '/api/mandates/trading-book?' +
    new URLSearchParams({
      account: props.master,
      day: props.day,
      currency: props.currency,
      view: 'family',
    }),
)
const { data, error, refresh } = useRead<Monitor>(path, false, 10000)
const account = shallowRef(''),
  trader = shallowRef('')
const detail = shallowRef<
  Pick<Bucket, 'account' | 'trader' | 'contract' | 'currency'> & {
    market?: string
    product?: string
    counter?: string
    counterVersion?: string
  }
>()
watch(data, () => {
  detail.value = undefined
})
const valuationAt = computed(() => data.value?.members?.find((m) => m.valuationAt)?.valuationAt)
const accounts = computed(() => data.value?.buckets.filter((b) => b.account === account.value) ?? [])
const traders = computed(() => [...new Set(accounts.value.map((b) => b.trader))].sort())
const contracts = computed(() => accounts.value.filter((b) => trader.value === b.trader))
const filter = shallowRef<Filter>('全部')
const classified = computed(() => classify(data.value))
const visible = computed(() => classified.value.filter((m) => m.tags.includes(filter.value)))
function changeFilter(key: Filter) {
  filter.value = key
  select('')
}
function select(id: string) {
  account.value = id
  trader.value = traders.value[0] ?? ''
}
function reload() {
  select('')
  refresh()
}
</script>
<template>
  <el-dialog
    :model-value="true"
    title="主子账户风险监控"
    width="min(1040px,96vw)"
    @close="$emit('close')"
  >
    <div class="risk-panel">
      <div class="strip">
        <strong>主账户 {{ master }}</strong
        ><span>{{ day }} · {{ currency }} · 离线模拟</span><span class="grow" /><el-button
          @click="reload"
          >刷新快照</el-button
        >
      </div>
      <p v-if="error" role="alert" class="negative">{{ error }}</p>
      <p v-else-if="!data" role="status">读取中…</p>
      <p v-else-if="data.master !== master || data.currency !== currency || !data.members" role="alert">
        服务未返回对应的主子账户快照
      </p>
      <p v-else-if="!data.members.length">当前实例暂无该主账户的同币种模拟账簿</p>
      <template v-else>
        <p class="strip">
          主子合计剩余 <strong>{{ data.remaining || '—' }}</strong>
          <span class="muted">快照 {{ timestamp(data.at) }}（北京）</span>
        </p>
        <p v-if="data.basis" role="alert" class="warn">{{ data.basis }}</p>
        <div v-if="data.settlements?.length" class="scroll">
          <table aria-label="模拟核心结算回执">
            <thead>
              <tr>
                <th>市场</th>
                <th>交易日</th>
                <th>日历版本</th>
                <th>截止时核心版本</th>
                <th>核心上场记录</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="cut in data.settlements" :key="cut.market">
                <td>{{ cut.market }}</td>
                <td>{{ cut.day }}</td>
                <td>{{ cut.calendarVersion }}</td>
                <td>{{ cut.ownerCut }}</td>
                <td :class="{ warn: cut.revision === '0' }">
                  {{
                    cut.revision === '0'
                      ? '已截止，尚无上场回执'
                      : cut.revision === '1'
                        ? '首次上场已确认'
                        : '重新上场已确认 · 第 ' + cut.revision + ' 次'
                  }}
                </td>
              </tr>
            </tbody>
          </table>
          <p class="footnote">
            仅列出模拟核心已确认截止的市场。上场次数以核心回执为准，与管理端结算单版本分开记录。
          </p>
        </div>
        <p v-else-if="!data.basis" class="footnote">当前快照暂无模拟核心结算回执</p>
        <PerformanceTable
          v-if="data.performance"
          :rows="data.performance"
          :master="data.master"
          :pin="data.pin"
          :day="day"
          :currency="currency"
          @inspect="(row) => (detail = { ...row, currency })"
        />
        <p v-else class="footnote">当前快照的成交业绩不可用</p>
        <div class="strip" role="group" aria-label="按预警筛选账户">
          <el-button
            v-for="key in filters"
            :key="key"
            :aria-pressed="filter === key"
            :type="filter === key ? 'primary' : 'default'"
            size="small"
            @click="changeFilter(key)"
          >
            {{ key }} {{ classified.filter((m) => m.tags.includes(key)).length }}
          </el-button>
          <span class="muted">按户统计，同一账户可有多项提示</span>
        </div>
        <p v-if="!visible.length" role="status">当前筛选无匹配账户</p>
        <div v-else class="scroll">
          <table aria-label="主子账户风险快照">
            <thead>
              <tr>
                <th>交易账户</th>
                <th>预警</th>
                <th>账簿基准</th>
                <th>剩余</th>
                <th>模拟浮盈亏</th>
                <th>动态权益</th>
                <th>风险度</th>
                <th>已确认净损益</th>
                <th>每户亏损限额</th>
                <th>挂单冻结</th>
                <th>持仓保证金</th>
                <th>成交手续费</th>
                <th>待撤笔数</th>
                <th>核验提示</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="m in visible" :key="m.account" :class="{ chosen: m.account === account }">
                <td>
                  <button class="link" :aria-pressed="m.account === account" @click="select(m.account)">
                    {{ m.account }} · {{ m.account === master ? '主' : '子' }}
                  </button>
                </td>
                <td>
                  <span
                    :class="{
                      negative: m.tags.includes('风险预警'),
                      warn: m.tags.length > 1 && !m.tags.includes('风险预警'),
                    }"
                    >{{ m.summary }}</span
                  >
                </td>
                <td>{{ m.base }}</td>
                <td>{{ m.remaining ?? '—' }}</td>
                <td :class="{ negative: m.floating?.startsWith('-') }">{{ m.floating ?? '—' }}</td>
                <td>{{ m.dynamicEquity ?? '—' }}</td>
                <td>
                  {{ m.riskPercent ? m.riskPercent + '%' : '—' }}
                  <div
                    v-for="line in m.riskLines"
                    :key="line.market"
                    :class="{ negative: line.reached }"
                  >
                    <small>{{ line.market }} · #{{ line.version }} · {{ line.threshold }}%</small>
                  </div>
                </td>
                <td :class="{ negative: m.confirmedNet?.startsWith('-') }">
                  {{ m.confirmedNet ?? '—' }}
                </td>
                <td :class="{ negative: m.lossWarning }">
                  {{ m.lossLimit ?? '—' }} <small v-if="m.lossCase">#{{ m.lossCase }}</small>
                </td>
                <td>{{ m.held ?? '—' }}</td>
                <td>{{ m.margin ?? '—' }}</td>
                <td>{{ m.fee ?? '—' }}</td>
                <td :class="{ warn: m.pending }">{{ m.pending ?? '—' }}</td>
                <td class="warn">
                  {{
                    [
                      m.lossWarning,
                      m.riskLineWarning,
                      m.valuationWarning,
                      m.warning,
                      m.positionWarning,
                      m.quantityWarning,
                    ]
                      .filter(Boolean)
                      .join(' · ') || '—'
                  }}
                </td>
              </tr>
            </tbody>
          </table>
        </div>
        <p class="footnote" v-if="valuationAt">
          模拟估值时点 {{ valuationAt }} ·
          按一档对手价估值。风险度为持仓保证金占模拟动态权益的比例。盘口不全时不汇总浮盈亏。
        </p>
        <p class="footnote">
          已确认净损益为平仓盈亏与结算盯市盈亏之和扣除成交手续费，不含实时浮盈亏。限额按查询时有效的最小值显示，达到限额即限制后续开仓。
        </p>
        <p v-if="!account" class="muted">选择账户编号，按交易员、合约查看委托。</p>
        <p v-else-if="!traders.length">{{ account }} 暂无该币种的委托或未定币种的拒单</p>
        <template v-else>
          <p class="strip">
            <strong>{{ account }}</strong><label
              >交易员
              <select v-model="trader" class="field" aria-label="核对交易员">
                <option v-for="t in traders" :key="t">{{ t }}</option>
              </select></label
            ><span class="muted">按最新委托状态统计，待撤手数仍计入挂单。</span>
          </p>
          <div class="scroll">
            <table aria-label="交易员合约风险">
              <thead>
                <tr>
                  <th>合约</th>
                  <th>币种</th>
                  <th>委托笔数</th>
                  <th>挂单手数</th>
                  <th>成交手数</th>
                  <th>待撤笔数</th>
                  <th>拒单笔数</th>
                  <th>核对</th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="b in contracts" :key="b.contract + '/' + b.currency">
                  <td>{{ b.contract }}</td>
                  <td>{{ b.currency || '未定币种' }}</td>
                  <td>{{ b.orders }}</td>
                  <td>{{ b.working }}</td>
                  <td>{{ b.executed }}</td>
                  <td :class="{ warn: b.pending }">{{ b.pending }}</td>
                  <td :class="{ negative: b.rejected }">{{ b.rejected }}</td>
                  <td><button class="link" @click="detail = b">查看委托</button></td>
                </tr>
              </tbody>
            </table>
          </div>
          <p class="footnote">未定币种的前置拒单单列，不计入所选币种。未触发的策略观察不计为委托。</p>
        </template>
      </template>
    </div>
  </el-dialog>
  <TradingBook
    v-if="detail && data"
    :day="day"
    :account="detail.account"
    :drill="{
      ...(detail.counter && detail.counterVersion
        ? {
            market: detail.market ?? '',
            product: detail.product ?? '',
            counter: detail.counter,
            counterVersion: detail.counterVersion,
          }
        : {}),
      pin: data.pin,
      trader: detail.trader,
      contract: detail.contract,
      currency: detail.currency,
    }"
    @close="detail = undefined"
  />
</template>
<style scoped>
.chosen td {
  background: var(--soft);
}
td,
th {
  font-variant-numeric: tabular-nums;
  text-align: right;
}
td:first-child,
th:first-child {
  text-align: left;
}
.scroll {
  max-height: 32vh;
  overflow: auto;
}
</style>
