<script setup lang="ts">
import { computed, ref, shallowRef, watch } from 'vue'
import { useRead } from '../useRead'
import { rights, type TradePurpose, when, quantityText, type Caps, type Usage } from './model'
const props = defineProps<{
  account: string
  day: string
  drill?: {
    market?: string
    product?: string
    counter?: string
    counterVersion?: string
    pin: string
    trader: string
    contract: string
    currency: string
  }
}>()
defineEmits<{ close: [] }>()
const fields = {
  managed: '管理端可用扣除分配',
  base: '模拟账簿基准',
  held: '挂单冻结',
  margin: '持仓保证金',
  realized: '累计平仓盈亏',
  marked: '累计盯市盈亏',
  floating: '模拟浮动盈亏',
  dynamicEquity: '模拟动态权益',
  riskPercent: '模拟风险度（%）',
  fee: '成交手续费',
  remaining: '本户剩余',
  family: '主子合计剩余',
}
type Position = {
  markTime?: string
  markSource?: string
  markPrice?: string
  floating?: string
  contract: string
  counter: string
  counterVersion: string
  multiplier: string
  purpose: TradePurpose
  side: 'long' | 'short'
  lots: number
  overnightLots?: number
  locked: number
  free: number
  notional: string
  average: string
  margin: string
}
type Row = {
  valuationAt?: string
  valuationWarning?: string
  riskLineWarning?: string
  riskLines?: import('../risk/familyAlerts').Member['riskLines']
  currentGrant?: string
  currentCaps?: Caps
  quantityWarning?: string
  quantities?: (Usage & {
    contract: string
    opened: number
    working: number
    position: number
    grossLeft?: string
    dayLeft?: string
  })[]
  positions?: Position[]
  positionWarning?: string
  currency: string
  master: string
  at: string
  basis: string
  warning?: string
  pending?: number
} & Partial<Record<keyof typeof fields, string>>
const states = {
  working: '挂单',
  pending: '待撤',
  filled: '已成交',
  cancelled: '已撤余',
  rejected: '已拒绝',
}
const scopes: Record<string, string> = {
  system: '系统',
  exchange: '交易所',
  product: '品种',
  contract: '合约',
  counter: '柜台',
  group: '账户组',
  master: '主账户',
  account: '账户',
}
type Evidence = {
  lotPolicy?: { market: string; day: string; lots: number; id: string }
  at: string
  master: string
  vendor: string
  counterVersion: string
  revision: string
  fundVersion: string
  masterScope?: import('./model').ScopeReceipt
  grant: string
  receipt: string
  margin: string
  fee: string
  sources: {
    kind: string
    scope: string
    target: string
    batch: string
    version: string
    start: string
  }[]
}
const outcomes = { quiet: '未触发', denied: '触发后拒绝', admitted: '触发后准入' }
type Observation = {
  conditional?: boolean
  trader: string
  strategy: string
  contract: string
  counter: string
  request: string
  direction: 'buy' | 'sell'
  sequence: number
  threshold: string
  bid: string
  ask: string
  bidLots: string
  askLots: string
  exchange: string
  received: string
  at: string
  result: keyof typeof outcomes
  reason?: string
}
type Order = {
  overnight?: boolean
  orderType?: string
  caps?: Caps
  before?: Usage
  evidence?: Evidence
  offset?: string
  realized?: string
  released?: string
  trader: string
  strategy?: string
  request: string
  row: number
  contract: string
  counter?: string
  currency?: string
  direction: string
  price: string
  lots: number
  executed: number
  cancelled: number
  working: number
  state: keyof typeof states
  reason?: string
  margin?: string
  held?: string
  fee?: string
}
const phases = {
  initial: '首次受理',
  fill: '后续成交',
  pending: '待撤中成交',
  confirm: '撤余确认时成交',
}
type Execution = Order & {
  sequence: number
  phase: keyof typeof phases
  delta: number
  deltaFee: string
  deltaMargin: string
}
const draft = ref(''),
  filter = ref(''),
  state = ref(''),
  page = ref(1),
  snapshot = ref('')
function search() {
  page.value = 1
  snapshot.value = ''
  filter.value = draft.value.trim()
  refresh()
}
function turn(next: number) {
  if (!data.value) return
  snapshot.value = next === 1 ? '' : data.value.snapshot
  page.value = next
}
const path = computed(
  () =>
    '/api/mandates/trading-book?' +
    new URLSearchParams({
      ...props.drill,
      account: props.account,
      day: props.day,
      filter: filter.value,
      state: state.value,
      page: String(page.value),
      snapshot: snapshot.value,
    }),
)
const { data, error, refresh } = useRead<{
  rows: Row[]
  orders: Order[]
  executions?: Execution[]
  observations?: Observation[]
  total: number
  size: number
  snapshot: string
  at?: string
}>(path, false, 10000)
const expanded = shallowRef<Order>()
watch(data, () => {
  expanded.value = undefined
})
function amount(value?: string) {
  if (value == null) return '—'
  const [whole, frac] = value.split('.')
  return whole.replace(/\B(?=(\d{3})+(?!\d))/g, ',') + (frac ? '.' + frac : '')
}
</script>
<template>
  <el-dialog :model-value="true" title="模拟资金核对" width="min(1160px,96vw)" @close="$emit('close')">
    <p>交易账户 {{ account }} · {{ day }} · 仅限当前实例离线模拟</p>
    <p v-if="drill">
      委托范围 · {{ drill.trader }} · {{ drill.contract }} · {{ drill.currency || '未定币种'
      }}<template v-if="drill.counter">
        · {{ drill.counter }} v{{ drill.counterVersion }} · 仅含已成交委托</template
      >。资金和持仓展示账户全貌。
    </p>
    <p v-if="error" role="alert" class="negative">{{ error }}</p>
    <p v-else-if="!data" role="status">读取中…</p>
    <p v-else-if="!data.rows.length" role="status">当前实例暂无该账户的模拟账簿</p>
    <section v-for="r in data?.rows" :key="r.currency">
      <strong>{{ r.currency }} · 主账户 {{ r.master }}</strong>
      <p>核心快照 {{ when(r.at) }}（北京时间） · {{ r.basis }}</p>
      <p v-if="r.warning" role="alert" class="warn">{{ r.warning }}</p>
      <p v-for="line in r.riskLines" :key="line.market" :class="line.reached ? 'warn' : 'muted'">
        {{ line.market }} · {{ line.day }} 起 · #{{ line.version }} · 风险度预警线 {{ line.threshold }}%
        · {{ line.reached ? '已达线' : '未达线' }}
      </p>
      <p v-if="r.riskLineWarning" class="warn">{{ r.riskLineWarning }}</p>
      <p v-if="r.valuationWarning" class="warn" role="alert">{{ r.valuationWarning }}</p>
      <p v-if="r.valuationAt" class="muted">
        模拟估值时点 {{ r.valuationAt }} ·
        多头用买一，空头用卖一。价格来自提交的模拟盘口，仅供核对，不计入可用额度或亏损限制。
      </p>
      <p v-if="r.pending">{{ r.pending }} 笔撤单待确认，挂单仍占用额度</p>
      <dl>
        <div v-for="(label, key) in fields" :key="key">
          <dt>{{ label }}</dt>
          <dd>{{ amount(r[key]) }}</dd>
        </div>
      </dl>
      <strong>合约用量 · {{ r.currency }}（手）</strong>
      <p v-if="r.quantityWarning" class="warn" role="alert">{{ r.quantityWarning }}</p>
      <p v-if="!r.quantities && !r.quantityWarning">数量占用不可用</p>
      <p v-else-if="r.quantities?.length === 0">暂无开仓记录</p>
      <template v-if="r.quantities?.length">
        <p v-if="r.currentCaps">
          当前授权 {{ r.currentGrant }} · 单笔 {{ r.currentCaps.orderLots ?? '未设' }} · 持仓
          {{ r.currentCaps.grossLots ?? '未设' }} · 当日开仓 {{ r.currentCaps.dayLots ?? '未设' }}
        </p>
        <div class="grid-scroll positions">
          <table class="quantities" :aria-label="'合约用量 ' + r.currency">
            <thead>
              <tr>
                <th>合约</th>
                <th>当日开仓成交</th>
                <th>开仓挂单</th>
                <th>双向持仓</th>
                <th>持仓占用</th>
                <th>持仓额度剩余</th>
                <th>当日开仓占用</th>
                <th>当日开仓额度剩余</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="q in r.quantities" :key="q.contract">
                <td>{{ q.contract }}</td>
                <td>{{ q.opened }}</td>
                <td>{{ q.working }}</td>
                <td>{{ q.position }}</td>
                <td>{{ q.gross }}</td>
                <td :class="{ warn: q.grossLeft === '0' }">
                  {{ q.grossLeft ?? (r.currentCaps && !r.currentCaps.grossLots ? '未设' : '—') }}
                </td>
                <td>{{ q.day }}</td>
                <td :class="{ warn: q.dayLeft === '0' }">
                  {{ q.dayLeft ?? (r.currentCaps && !r.currentCaps.dayLots ? '未设' : '—') }}
                </td>
              </tr>
            </tbody>
          </table>
        </div>
        <p>
          两项占用均含开仓挂单，撤余确认后释放。剩余按当前授权与快照计算，实际下单还需核验权限、资金和交易规则。
        </p>
      </template>
      <strong>当日持仓 · {{ r.currency }}</strong>
      <p v-if="r.positionWarning" role="alert" class="warn">{{ r.positionWarning }}</p>
      <p v-else-if="!r.positions">当前持仓不可用</p>
      <p v-else-if="!r.positions.length">当前无未平今仓</p>
      <template v-else>
        <p>隔夜预留为按隔夜规则开仓的未平手数，含平仓锁定，尚未跨日结转。</p>
        <div class="grid-scroll positions">
          <table :aria-label="'当日持仓 ' + r.currency">
            <thead>
              <tr>
                <th>合约</th>
                <th>原柜台 / 版本</th>
                <th>用途</th>
                <th>方向</th>
                <th>持仓</th>
                <th>其中隔夜预留</th>
                <th>平仓锁定</th>
                <th>未锁定</th>
                <th>乘数</th>
                <th>持仓成本均价</th>
                <th>持仓成本金额</th>
                <th>持仓保证金</th>
                <th>估值价</th>
                <th>浮动盈亏</th>
                <th>模拟盘口来源及时间</th>
              </tr>
            </thead>
            <tbody>
              <tr
                v-for="p in r.positions"
                :key="
                  [p.contract, p.counter, p.counterVersion, p.purpose, p.side, p.multiplier].join(':')
                "
              >
                <td>{{ p.contract }}</td>
                <td>{{ p.counter }} / {{ p.counterVersion }}</td>
                <td>{{ rights[p.purpose] }}</td>
                <td>{{ p.side === 'long' ? '多' : '空' }}</td>
                <td>{{ p.lots }}</td>
                <td>{{ p.overnightLots ?? '—' }}</td>
                <td>{{ p.locked }}</td>
                <td>{{ p.free }}</td>
                <td>{{ p.multiplier }}</td>
                <td>{{ amount(p.average) }}</td>
                <td>{{ amount(p.notional) }}</td>
                <td>{{ amount(p.margin) }}</td>
                <td>{{ amount(p.markPrice) }}</td>
                <td>{{ amount(p.floating) }}</td>
                <td>{{ p.markTime ? p.markSource + ' · ' + p.markTime : '—' }}</td>
              </tr>
            </tbody>
          </table>
        </div>
        <p class="muted">
          数量单位为手。待撤仍锁定，未锁定量还须核验当前路由和权限。均价按剩余成交手数加权，最多显示 8
          位小数。
        </p>
      </template>
    </section>
    <p>管理端资金按查询时读取。刷新只查看最近回执，不会同步划拨。缺少核对依据时显示“—”。</p>
    <section>
      <form class="filters" @submit.prevent="search">
        <strong>{{
          state === 'signals' ? '策略观察' : state === 'executions' ? '模拟成交' : '模拟委托'
        }}</strong>
        <select v-model="state" aria-label="委托状态" @change="search">
          <option value="">全部委托</option>
          <option v-if="!drill" value="signals">策略观察</option>
          <option value="executions">分次成交明细</option>
          <option value="active">活动委托</option>
          <option v-for="(label, key) in states" :key="key" :value="key">{{ label }}</option>
        </select>
        <input
          v-model="draft"
          aria-label="精确查询委托"
          placeholder="交易员、策略、合约、柜台或请求号"
          maxlength="32"
        />
        <el-button native-type="submit">查询</el-button>
        <span v-if="data?.orders"
          >{{ data.total }} {{ state === 'signals' ? '次 · 最新观察在前' : '笔 · 最新变化在前' }}</span
        >
      </form>
      <template v-if="data?.orders">
        <p v-if="data.rows.some((r) => r.warning)" class="warn">
          核心状态待核对，以下仅为最近一次已核验回执。
        </p>
        <template v-if="state === 'signals'">
          <p class="muted">
            价格以最小变动价位的倍数显示。仅列核心核验的模拟盘口，准入结果不随撤单或成交改变。
          </p>
          <p v-if="!data.observations">策略观察记录不可用</p>
          <p v-else-if="!data.observations.length">没有符合条件的策略观察</p>
          <div v-else class="grid-scroll">
            <table aria-label="策略观察明细">
              <thead>
                <tr>
                  <th>请求号</th>
                  <th>交易员 / 策略</th>
                  <th>合约 / 柜台</th>
                  <th>序号</th>
                  <th>触发方式</th>
                  <th>触发条件</th>
                  <th>买一 × 量</th>
                  <th>卖一 × 量</th>
                  <th>结果</th>
                  <th>交易所时间</th>
                  <th>接收时间</th>
                  <th>判断时间</th>
                </tr>
              </thead>
              <tbody>
                <template v-for="row in data.observations" :key="row.trader + ':' + row.request">
                  <tr>
                    <td>{{ row.request }}</td>
                    <td>{{ row.trader }} / {{ row.strategy }}</td>
                    <td>{{ row.contract }} / {{ row.counter }}</td>
                    <td>{{ row.sequence }}</td>
                    <td>
                      {{
                        row.conditional === true
                          ? '一次条件单'
                          : row.conditional === false
                            ? '连续策略'
                            : '—'
                      }}
                    </td>
                    <td>{{ row.direction === 'buy' ? '卖一 ≤' : '买一 ≥' }} {{ row.threshold }}</td>
                    <td>{{ row.bid }} × {{ row.bidLots }}</td>
                    <td>{{ row.ask }} × {{ row.askLots }}</td>
                    <td>{{ outcomes[row.result] }}</td>
                    <td>{{ row.exchange }}</td>
                    <td>{{ row.received }}</td>
                    <td>{{ row.at }}</td>
                  </tr>
                  <tr v-if="row.result === 'denied' && row.reason">
                    <td colspan="12" class="warn">{{ row.reason }}</td>
                  </tr>
                </template>
              </tbody>
            </table>
          </div>
        </template>
        <template v-else-if="state === 'executions'">
          <p class="muted">
            按回执增量列示。回执序号仅在本模拟账簿有效，未接入真实柜台成交号和成交时间。
          </p>
          <p v-if="!data.executions" role="alert">模拟成交明细不可用</p>
          <p v-else-if="!data.executions.length">没有符合条件的模拟成交</p>
          <div v-else class="grid-scroll">
            <table aria-label="模拟分次成交明细">
              <thead>
                <tr>
                  <th>回执序号</th>
                  <th>成交阶段</th>
                  <th>请求号 / 行</th>
                  <th>交易员 / 策略</th>
                  <th>合约</th>
                  <th>柜台 / 版本</th>
                  <th>方向</th>
                  <th>成交价</th>
                  <th>本次手数</th>
                  <th>累计手数</th>
                  <th>本次手续费</th>
                  <th>本次开仓保证金</th>
                  <th>币种</th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="x in data.executions" :key="x.sequence">
                  <td>{{ x.sequence }}</td>
                  <td>{{ phases[x.phase] }}</td>
                  <td>{{ x.request }} / {{ x.row }}</td>
                  <td>{{ x.trader }} / {{ x.strategy || '—' }}</td>
                  <td>{{ x.contract }}</td>
                  <td>{{ x.counter || '—' }} / {{ x.evidence?.counterVersion || '—' }}</td>
                  <td>
                    {{ x.direction === 'buy' ? '买' : '卖'
                    }}{{ x.offset === 'open' ? '开' : x.offset === 'closeToday' ? '平今' : '平' }}
                  </td>
                  <td>{{ x.price || '—' }}</td>
                  <td>{{ x.delta }}</td>
                  <td>{{ x.executed }}</td>
                  <td>{{ amount(x.deltaFee) }}</td>
                  <td>{{ amount(x.deltaMargin) }}</td>
                  <td>{{ x.currency || '—' }}</td>
                </tr>
              </tbody>
            </table>
          </div>
        </template>
        <div v-else-if="data.orders.length" class="grid-scroll">
          <table aria-label="模拟委托明细">
            <thead>
              <tr>
                <th>请求号 / 行</th>
                <th>交易员 / 策略</th>
                <th>合约 / 柜台</th>
                <th>方向 / 价格</th>
                <th>状态</th>
                <th>委托</th>
                <th>成交</th>
                <th>已撤</th>
                <th>挂单</th>
                <th>冻结</th>
                <th>成交保证金</th>
                <th>手续费</th>
                <th>币种</th>
              </tr>
            </thead>
            <tbody>
              <template v-for="o in data.orders" :key="o.trader + ':' + o.request + ':' + o.row">
                <tr>
                  <td>
                    <button
                      v-if="o.evidence"
                      type="button"
                      class="trace"
                      :aria-label="'准入依据 ' + o.trader + ' ' + o.request + ' 第' + o.row + '行'"
                      :aria-expanded="expanded === o"
                      @click="expanded = expanded === o ? undefined : o"
                    >
                      {{ expanded === o ? '▾' : '▸' }} {{ o.request }} / {{ o.row }}</button
                    ><template v-else>{{ o.request }} / {{ o.row }}</template>
                  </td>
                  <td>{{ o.trader }} / {{ o.strategy || '—' }}</td>
                  <td>{{ o.contract }} / {{ o.counter || '—' }}</td>
                  <td>
                    {{ o.direction === 'buy' ? '买' : '卖'
                    }}{{
                      o.offset === 'open'
                        ? '开'
                        : o.offset === 'closeToday'
                          ? '平今'
                          : o.offset === 'close'
                            ? '平'
                            : ''
                    }}
                    <template v-if="o.overnight"> · 隔夜预留</template> /
                    {{ o.orderType === 'market' ? '市价余撤 · ' : '' }}{{ o.price }}
                  </td>
                  <td>{{ states[o.state] }}</td>
                  <td>{{ o.lots }}</td>
                  <td>{{ o.executed }}</td>
                  <td>{{ o.cancelled }}</td>
                  <td>{{ o.working }}</td>
                  <td>{{ amount(o.held) }}</td>
                  <td>{{ amount(o.margin) }}</td>
                  <td>{{ amount(o.fee) }}</td>
                  <td>{{ o.currency || '—' }}</td>
                </tr>
                <tr v-if="expanded === o && o.evidence">
                  <td colspan="13" class="evidence">
                    <strong>委托准入依据 · {{ when(o.evidence.at) }}（北京时间）</strong>
                    <p v-if="o.caps && o.before">{{ quantityText(o.caps, o.before) }}</p>
                    <dl>
                      <div>
                        <dt>主账户</dt>
                        <dd>{{ o.evidence.master }}</dd>
                      </div>
                      <div>
                        <dt>原柜台</dt>
                        <dd>
                          {{ o.evidence.vendor }} · {{ o.counter }} · 版本
                          {{ o.evidence.counterVersion }}
                        </dd>
                      </div>
                      <div>
                        <dt v-if="o.evidence.lotPolicy">市场上限</dt>
                        <dd v-if="o.evidence.lotPolicy">
                          {{ o.evidence.lotPolicy.market }} · #{{ o.evidence.lotPolicy.id }} ·
                          {{ o.evidence.lotPolicy.day }} ·
                          {{
                            o.evidence.lotPolicy.lots ? o.evidence.lotPolicy.lots + ' 手' : '无额外上限'
                          }}
                        </dd>
                        <dt>账户版本 / 资金版本</dt>
                        <dd>{{ o.evidence.revision }} / {{ o.evidence.fundVersion }}</dd>
                      </div>
                      <div>
                        <dt>授权编号</dt>
                        <dd>{{ o.evidence.grant }}</dd>
                      </div>
                      <div v-if="o.evidence.masterScope">
                        <dt>主账户范围 / 原回执</dt>
                        <dd>
                          #{{ o.evidence.masterScope.grant }} ·
                          {{ o.evidence.masterScope.mode === 'restrict' ? '取主子交集' : '独立授权' }} ·
                          {{ o.evidence.masterScope.receipt }}
                        </dd>
                      </div>
                      <div>
                        <dt>原预占保证金</dt>
                        <dd>{{ amount(o.evidence.margin) }} {{ o.currency }}</dd>
                      </div>
                      <div>
                        <dt>原预占手续费</dt>
                        <dd>{{ amount(o.evidence.fee) }} {{ o.currency }}</dd>
                      </div>
                      <template v-if="o.offset === 'close' || o.offset === 'closeToday'">
                        <div>
                          <dt>累计释放保证金</dt>
                          <dd>{{ amount(o.released) }} {{ o.currency }}</dd>
                        </div>
                        <div>
                          <dt>累计平仓盈亏</dt>
                          <dd>{{ amount(o.realized) }} {{ o.currency }}</dd>
                        </div>
                      </template>
                      <div class="receipt">
                        <dt>授权回执</dt>
                        <dd>{{ o.evidence.receipt }}</dd>
                      </div>
                    </dl>
                    <div
                      v-for="src in o.evidence.sources"
                      :key="src.kind + ':' + src.scope + ':' + src.batch"
                      class="source"
                    >
                      <strong>{{ src.kind === 'margin' ? '保证金' : '手续费' }}</strong> ·
                      {{ scopes[src.scope] || src.scope }} {{ src.target }} · 费率批次 {{ src.batch }} ·
                      版本 {{ src.version }} · {{ src.start }} 生效
                    </div>
                  </td>
                </tr>
                <tr v-if="o.reason">
                  <td class="warn" colspan="13">
                    {{ o.reason
                    }}<template v-if="o.caps && o.before">
                      · {{ quantityText(o.caps, o.before) }}</template
                    >
                  </td>
                </tr>
              </template>
            </tbody>
          </table>
        </div>
        <p v-else>没有符合条件的模拟委托</p>
        <div v-if="data.total > data.size" class="filters">
          <el-button :disabled="page === 1" @click="turn(page - 1)">上一页</el-button>
          <span>{{ page }} / {{ Math.ceil(data.total / data.size) }}</span>
          <el-button :disabled="page * data.size >= data.total" @click="turn(page + 1)"
            >下一页</el-button
          >
        </div>
      </template>
      <p v-else-if="data">委托明细不可用</p>
    </section>
    <template #footer
      ><el-button @click="$emit('close')">关闭</el-button
      ><el-button type="primary" @click="search">刷新快照</el-button></template
    >
  </el-dialog>
</template>
<style scoped>
.trace {
  font: inherit;
  color: var(--el-color-primary);
  cursor: pointer;
  background: none;
  border: 0;
  padding: 3px 0;
}
.trace:hover {
  text-decoration: underline;
}
td.evidence {
  white-space: normal;
  overflow-wrap: anywhere;
  background: var(--el-bg-color);
  text-align: left;
}
.receipt {
  grid-column: 1/-1;
}
.source {
  line-height: 1.8;
}

.filters {
  display: flex;
  gap: 8px;
  align-items: center;
  flex-wrap: wrap;
  margin: 6px 0;
}
.filters input {
  flex: 1;
  min-width: 0;
  max-width: 350px;
  width: 100%;
  flex-basis: 240px;
}
.grid-scroll {
  max-height: 40vh;
  overflow: auto;
}
table {
  width: 100%;
  border-collapse: collapse;
  font-size: 12px;
  font-variant-numeric: tabular-nums;
}
td,
th {
  padding: 7px 8px;
  text-align: right;
  white-space: nowrap;
  border-bottom: 1px solid var(--line);
}
th {
  position: sticky;
  top: 0;
  background: var(--el-fill-color-light);
}
td:nth-child(-n + 5),
th:nth-child(-n + 5) {
  text-align: left;
}
.positions {
  max-height: 24vh;
  margin: 8px 0;
}
.quantities td:nth-child(n + 2),
.quantities th:nth-child(n + 2),
.positions td:nth-child(5),
.positions th:nth-child(5) {
  text-align: right;
}
.warn {
  color: var(--el-color-warning-dark-2);
}

section {
  border-top: 1px solid var(--el-border-color);
  padding-top: 12px;
}
dl {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(min(100%, 310px), 1fr));
  gap: 1px 18px;
}
dl div {
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: 6px;
  padding: 9px;
  background: var(--el-fill-color-light);
}
dd {
  font-variant-numeric: tabular-nums;
  color: var(--el-text-color-primary);
  font-weight: 600;
  margin: 0 0 0 auto;
  overflow-wrap: anywhere;
}
p {
  line-height: 1.6;
}
</style>
