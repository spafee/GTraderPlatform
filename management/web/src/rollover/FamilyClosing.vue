<script setup lang="ts">
import { computed, ref, shallowRef, watch } from 'vue'
import FamilyPeriod from './FamilyPeriod.vue'
import { useRoute } from 'vue-router'
import { useSession } from '../session'
import { useRead } from '../useRead'
import { api, errorText } from '../api'
import { portfolioEndpoint } from './portfolio'
import { decimalLabel } from './ledger'
import { ElMessage } from 'element-plus'

type Line = {
  master: string
  account: string
  currency: string
  count: number
  bill: Record<string, string> | null
}
type Book = Line & {
  exchangeMargin?: string
  stream: string
  market: string
  contract: string
  counter: string
  version: string
  issue: string
}
interface Counter {
  code: string
  vendor: string
  external: string
  broker: string
  id: string
  snapshot: string
  author: string
  reviewer: string
  reason: string
  stale: boolean
  csv: string
  template: string
  issue: string
  differences: string[] | null
}
interface Report {
  day: string
  masters: Line[]
  accounts: Line[]
  books: Book[]
  counters: Counter[]
}
const session = useSession()
const route = useRoute()
const day = ref(
  typeof route.query.day === 'string' ? route.query.day : (session.user?.businessDay ?? '2026-12-25'),
)
const showPeriod = ref(false)
function inspectDay(next: string) {
  showPeriod.value = false
  if (day.value === next) refresh()
  else day.value = next
}
const endpoint = portfolioEndpoint + '/families'
const url = computed(() => (day.value ? endpoint + '?day=' + encodeURIComponent(day.value) : ''))
const { data, error, refresh } = useRead<Report>(url)
const report = computed(() => (data.value?.day === day.value ? data.value : undefined))
const active = shallowRef<Counter>()
const busy = ref(false),
  reason = ref(''),
  csv = ref(''),
  issue = ref('')
const columns = {
  opening: '期初',
  holdingPnl: '持仓盈亏',
  closePnl: '平仓盈亏',
  fee: '手续费',
  exchangeCost: '交易所费用',
  margin: '保证金',
  balance: '结算余额',
  available: '日结可用',
}
const groups = computed(() => [
  { title: '主账户汇总', rows: report.value?.masters },
  { title: '独立结算', rows: report.value?.accounts },
])
const canSubmit = computed(() => session.can('settlement.write'))
const canReview = computed(
  () =>
    active.value?.id &&
    !active.value.stale &&
    !active.value.reviewer &&
    active.value.author !== session.user?.username &&
    session.can('review') &&
    active.value.differences?.length === 0,
)
watch(url, () => {
  active.value = undefined
})
function open(c: Counter) {
  active.value = c
  reason.value = ''
  issue.value = ''
  csv.value = c.template
}
function status(c: Counter) {
  if (c.issue) return c.issue
  if (c.stale) return '结算已变化，需重核'
  if (!c.id) return '待录入'
  if (c.differences?.length) return c.differences.length + ' 项差异'
  return c.reviewer ? '已复核' : '待复核'
}
async function submit(action: 'submit' | 'confirm') {
  const c = active.value
  if (!c || busy.value || !reason.value.trim()) return
  busy.value = true
  issue.value = ''
  try {
    await api(endpoint, {
      method: 'POST',
      body: JSON.stringify({
        day: day.value,
        action,
        counter: c.code,
        previous: c.id,
        snapshot: c.snapshot,
        reason: reason.value.trim(),
        csv: action === 'submit' ? csv.value : '',
      }),
    })
    active.value = undefined
    refresh()
    ElMessage.success(action === 'confirm' ? '复核完成' : '已保存，请核对差异')
  } catch (e) {
    issue.value = errorText(e)
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <div class="stack family">
    <section class="panel">
      <div class="phead">
        <h2>主子账户结算</h2>
        <div class="toolbar">
          <el-button v-if="session.can('report.read')" :disabled="busy" @click="showPeriod = true"
            >跨日结算分析</el-button
          >
          <label>结算日 <input v-model="day" type="date" :disabled="busy" /></label
          ><el-button :disabled="busy || !day" @click="refresh">刷新核对</el-button>
        </div>
      </div>
      <p class="hint">
        仅汇总登记时已关联柜台的组合账簿，按币种分列。主户自营与子户各计一次，汇总不再入账。
      </p>
      <p v-if="error" role="alert" class="empty">{{ error }}</p>
      <p v-else-if="!day" class="empty">请选择结算日</p>
      <p v-else-if="!report" class="empty">正在核验各账簿上场回执…</p>
      <p v-else-if="!report.books.length" class="empty">
        当日暂无账簿。请先配置主户路由，再到
        <router-link to="/rollover?schedule=1&portfolio=1">组合账簿</router-link> 登记账户与合约。
      </p>
      <p v-else-if="report.books.some((b) => b.issue)" role="alert" class="hint">
        部分账簿未核验。无归属的账簿不参与汇总，缺少有效回执的相关小计不可用，详见合约明细。
      </p>
    </section>
    <template v-if="report?.books.length">
      <section v-for="g in groups" :key="g.title" class="panel">
        <div class="phead">
          <h2>
            {{ g.title }}<small>{{ g.rows?.length }} 项</small>
          </h2>
        </div>
        <div class="scroll">
          <table :aria-label="g.title">
            <thead>
              <tr>
                <th>主账户</th>
                <th v-if="g.title === '独立结算'">结算账户</th>
                <th>币种</th>
                <th>账簿数</th>
                <th v-for="(title, k) in columns" :key="k">{{ title }}</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="r in g.rows" :key="[r.master, r.account, r.currency].join('/')">
                <th>{{ r.master }}</th>
                <td v-if="r.account">
                  {{ r.account }} {{ r.master === r.account ? '（主户自营）' : '' }}
                </td>
                <td>{{ r.currency }}</td>
                <td>{{ r.count }}</td>
                <td v-for="(_, k) in columns" :key="k">{{ decimalLabel(r.bill?.[k]) }}</td>
              </tr>
            </tbody>
          </table>
        </div>
      </section>
      <section class="panel">
        <div class="phead">
          <h2>柜台对账<small>按市场和合约汇总全部关联主户</small></h2>
        </div>
        <div class="scroll">
          <table aria-label="柜台对账">
            <thead>
              <tr>
                <th>柜台</th>
                <th>期货公司</th>
                <th>交易账号</th>
                <th>核对结果</th>
                <th>录入人</th>
                <th>复核人</th>
                <th>操作</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="c in report.counters" :key="c.code">
                <th>{{ c.code }} · {{ c.vendor }}</th>
                <td>{{ c.broker }}</td>
                <td>{{ c.external }}</td>
                <td>{{ status(c) }}</td>
                <td>{{ c.author || '—' }}</td>
                <td>{{ c.reviewer || '—' }}</td>
                <td>
                  <el-button link type="primary" :disabled="!c.snapshot" @click="open(c)"
                    >核对账单</el-button
                  >
                </td>
              </tr>
            </tbody>
          </table>
        </div>
      </section>
      <section class="panel">
        <div class="phead"><h2>合约明细</h2></div>
        <div class="scroll">
          <table aria-label="合约明细">
            <thead>
              <tr>
                <th>结算账户</th>
                <th>市场</th>
                <th>合约</th>
                <th>柜台</th>
                <th>开仓 / 平今 / 平昨（手）</th>
                <th>结存手数</th>
                <th>交易所保证金</th>
                <th>交易所费用</th>
                <th>余额</th>
                <th>上场状态</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="b in report.books" :key="b.stream">
                <th>{{ b.account }}</th>
                <td>{{ b.market }}</td>
                <td>{{ b.contract }}</td>
                <td>{{ b.counter || '未关联' }}</td>
                <td>
                  {{ decimalLabel(b.bill?.opened) }} / {{ decimalLabel(b.bill?.closeToday) }} /
                  {{ decimalLabel(b.bill?.closeYesterday) }}
                </td>
                <td>{{ decimalLabel(b.bill?.closingLots) }}</td>
                <td>{{ decimalLabel(b.exchangeMargin || undefined) }}</td>
                <td>{{ decimalLabel(b.bill?.exchangeCost) }}</td>
                <td>{{ decimalLabel(b.bill?.balance) }} {{ b.currency }}</td>
                <td>
                  <router-link
                    :to="{ path: '/rollover', query: { schedule: '1', stream: b.stream, day } }"
                    >{{ b.issue || '已上场 · 第 ' + b.version + ' 版' }}</router-link
                  >
                </td>
              </tr>
            </tbody>
          </table>
        </div>
      </section>
    </template>
    <FamilyPeriod v-if="showPeriod" :day="day" @close="showPeriod = false" @inspect="inspectDay" />
    <el-dialog
      v-if="active"
      :model-value="true"
      :title="day + ' · ' + active.code + ' · ' + active.external"
      width="min(840px,96vw)"
      :close-on-click-modal="false"
      :close-on-press-escape="!busy"
      :show-close="!busy"
      @close="active = undefined"
    >
      <p>{{ status(active) }}　{{ active.reason }}</p>
      <template v-if="active.id"
        ><p>{{ active.stale ? '原版本账单，已失效' : '已提交账单' }} · {{ active.id }}</p>
        <pre>{{ active.csv }}</pre>
      </template>
      <ul v-if="active.differences?.length">
        <li v-for="s in active.differences" :key="s">{{ s }}</li>
      </ul>
      <template v-if="canSubmit && !canReview">
        <p>
          合约行依次填写结存手数、持仓盈亏、平仓盈亏、交易所费用、开仓手数、平今手数、平昨手数和交易所保证金。保证金按各账簿结算价和交易所隔夜标准计算，不含客户加收。TOTAL
          行仅填写最后三列的期初余额、净入金和期末余额。保留账号前导零，重新提交后需另一人复核。
        </p>
        <el-input v-model="csv" aria-label="柜台结算单" type="textarea" :rows="6" :disabled="busy" />
      </template>
      <el-input
        v-if="canSubmit || canReview"
        v-model="reason"
        aria-label="核对原因"
        placeholder="填写核对原因或凭据编号"
        maxlength="200"
        :disabled="busy"
      />
      <p v-if="issue" role="alert">{{ issue }}</p>
      <template #footer
        ><el-button :disabled="busy" @click="active = undefined">关闭</el-button>
        <el-button
          v-if="canReview"
          type="primary"
          :disabled="!reason.trim() || busy"
          @click="submit('confirm')"
          >确认复核</el-button
        >
        <el-button
          v-else-if="canSubmit"
          type="primary"
          :disabled="!reason.trim() || busy || !csv.trim()"
          @click="submit('submit')"
          >提交核对</el-button
        ></template
      >
    </el-dialog>
  </div>
</template>
<style scoped>
.family,
.panel {
  min-width: 0;
}
.phead {
  flex-wrap: wrap;
  gap: 8px;
}
.hint {
  padding: 0 var(--pad) 12px;
}
.scroll,
pre {
  overflow: auto;
  max-height: 45vh;
}
table {
  width: 100%;
  border-collapse: collapse;
  white-space: nowrap;
  font-variant-numeric: tabular-nums;
}
td,
th {
  padding: 9px 12px;
  text-align: right;
  border-bottom: 1px solid var(--line);
}
th:first-child {
  text-align: left;
}
thead {
  position: sticky;
  top: 0;
  background: var(--panel, #fff);
}
pre,
ul {
  max-height: 23vh;
  overflow: auto;
}
.el-input {
  margin-top: 12px;
}
</style>
