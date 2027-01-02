<script setup lang="ts">
import { computed, reactive, shallowRef } from 'vue'
import { Search, SlidersHorizontal } from '@lucide/vue'
import { fundAuditId, fundAuditValue, fundTitles } from './funds/audit'
import { roleSummary } from './access/model'
import PriceAuditTrace from './PriceAuditTrace.vue'
import { timestamp } from './format'
import type { AuditEvent } from './types'
import { useSession } from './session'
import { useRead } from './useRead'

defineProps<{ admin: boolean; page: string }>()

const results = { success: '成功', rejected: '已拒绝', failed: '失败' }
type Entry = AuditEvent & {
  requestId: string
  terminal: string
  route: string
  result: keyof typeof results
}
const advanced = [
  { key: 'from', title: '开始日期（北京）', date: true },
  { key: 'to', title: '结束日期（北京）', date: true },
  { key: 'username', title: '操作人', date: false },
  { key: 'action', title: '动作', date: false },
  { key: 'target', title: '对象', date: false },
  { key: 'requestId', title: '请求编号', date: false },
] as const
const defaults = {
  q: '',
  result: 'all',
  from: '',
  to: '',
  username: '',
  action: '',
  target: '',
  requestId: '',
}
const form = reactive({ ...defaults })
const applied = shallowRef({ ...defaults })
const expanded = shallowRef(false)
const current = shallowRef(1)
const detail = shallowRef<Entry>()
const steps: Record<string, string> = {
  cutoff: '截止',
  roll: '日切',
  settle: '结算',
  publish: '上场',
  revise: '更正上场',
}
type RuleTrace = {
  id: string
  setting: 'riskAlert' | 'maxLots'
  market: string
  day: string
  state: 'pending' | 'approved' | 'rejected'
  draft: number
  base: string
  prior: string
  amount: string
  applicant: string
  reason: string
  submittedAt: string
  applyRequest: string
  reviewer: string
  note: string
  reviewedAt: string | null
  reviewRequest: string
  tradeDay: string
  activeID: string
  activeValue: string | null
}
const session = useSession()
const fundId = computed(() => fundAuditId(detail.value))
const fundLinks = computed(
  () => fundId.value && session.can('accounts.read') && session.can('funds.read'),
)
const ruleUrl = computed(() => {
  const entry = detail.value
  if (
    !entry?.requestId ||
    entry.result !== 'success' ||
    !/^POST \/api\/policy\/market-(lots|risk)(\/:id\/review)?$/.test(entry.route) ||
    !session.can('monitor.read') ||
    !session.can('reference.read')
  )
    return ''
  return '/api/audit/market-rule?requestId=' + encodeURIComponent(entry.requestId)
})
const { data: rule, error: ruleError, refresh: reloadRule } = useRead<RuleTrace>(ruleUrl)
function formatRule(amount: string | null, setting: RuleTrace['setting']) {
  if (amount === null) return '无适用版本'
  if (amount === '0') return setting === 'maxLots' ? '无额外上限' : '未设置预警线'
  return amount + (setting === 'maxLots' ? ' 手' : '%')
}
type Trace = {
  market: string
  day: string
  origin: string
  batch: string
  step: string
  command: string
  received: boolean
}
const traceUrl = computed(() => {
  const entry = detail.value
  if (
    !entry?.requestId ||
    entry.result !== 'success' ||
    !/^POST \/api\/market-schedule\/(plans|revisions\/preview|portfolio\/(plans|revisions))$/.test(
      entry.route,
    )
  )
    return ''
  return '/api/audit/trace?requestId=' + encodeURIComponent(entry.requestId)
})
const {
  data: trace,
  error: traceError,
  refresh: reloadTrace,
} = useRead<{ items: Trace[]; more: boolean }>(traceUrl)
const active = computed(() => advanced.filter(({ key }) => applied.value[key]).length)
const url = computed(() => {
  const params = new URLSearchParams({ page: String(current.value), size: '20' })
  for (const [key, value] of Object.entries(applied.value)) {
    if (value.trim()) params.set(key, value.trim())
  }
  return '/api/audit?' + params
})
const { data, error, refresh } = useRead<{ items: Entry[]; total: number }>(url)

function find() {
  current.value = 1
  applied.value = { ...form }
  refresh()
}
function filterBy(values: Partial<typeof defaults> = {}) {
  detail.value = undefined
  expanded.value = Object.keys(values).length > 0
  Object.assign(form, defaults, values)
  find()
}

const titles: Record<string, string> = {
  id: '账户编号',
  name: '名称',
  status: '交易权限',
  version: '版本',
  group: '分组',
  marginRate: '保证金率 (%)',
  openRate: '开仓费率 (%)',
  closeRate: '平昨费率 (%)',
  todayRate: '平今费率 (%)',
  username: '用户名',
  role: '角色',
  permissions: '操作权限',
  enabled: '启用',
  builtin: '内置用户',
  allAccounts: '全部账户',
  groups: '账户组',
  accounts: '指定账户',
  code: '代码',
  market: '交易所',
  currency: '币种',
  product: '品种',
  expires: '到期日',
  multiplier: '合约乘数',
  tick: '最小变动价位',
  base: '基准币种',
  quote: '报价币种',
  day: '日期',
  rate: '汇率',
  state: '开市状态',
  note: '备注',
  timezone: '时区',
  setting: '参数',
  value: '参数值',
  revision: '数据版本',
  filter: '筛选',
  q: '关键词',
  alert: '仅预警账户',
  count: '记录数',
  tradingDay: '交易日',
}

function flatten(snapshot: Entry['before']) {
  const fields = new Map<string, { label: string; value: unknown }>()
  function walk(obj: Record<string, unknown>, path: string[]) {
    for (const [key, value] of Object.entries(obj)) {
      const parts = [...path, key]
      if (value && typeof value === 'object' && !Array.isArray(value)) {
        walk(value as Record<string, unknown>, parts)
      } else {
        const fund = fundId.value && parts.length === 1
        const label =
          (fund && fundTitles[key]) ||
          parts
            .filter((p) => p !== 'fields')
            .map((p) => titles[p] || p)
            .join(' / ')
        fields.set(JSON.stringify(parts), { label, value: fund ? fundAuditValue(obj, key) : value })
      }
    }
  }
  if (snapshot) walk(snapshot, [])
  return fields
}

function display(value: unknown, label: string) {
  if (value === undefined) return '—'
  if (value === null) return '空值'
  if (value === '') return '空文本'
  if (typeof value === 'boolean') return value ? '是' : '否'
  if (Array.isArray(value)) {
    if (!value.length) return '无'
    if (value.every((v) => typeof v === 'string')) {
      return label === titles.permissions ? roleSummary(value) : value.join('、')
    }
    return JSON.stringify(value, null, 2)
  }
  return String(value)
}

const changes = computed(() => {
  const before = flatten(detail.value?.before ?? null)
  const after = flatten(detail.value?.after ?? null)
  const diff = []
  for (const [key, { label }] of new Map([...before, ...after])) {
    const prev = before.get(key)?.value
    const next = after.get(key)?.value
    if (JSON.stringify(prev) !== JSON.stringify(next)) {
      diff.push({ key, label, prev: display(prev, label), next: display(next, label) })
    }
  }
  return diff
})
</script>

<template>
  <section class="panel">
    <form class="phead" role="search" @submit.prevent="find">
      <el-input
        class="keyword"
        v-model="form.q"
        name="log-search"
        aria-label="搜索操作日志"
        clearable
        maxlength="80"
        autocomplete="off"
        placeholder="操作人、动作、对象、原因或请求编号"
        @clear="find"
      >
        <template #prefix><Search :size="15" aria-hidden="true" /></template>
      </el-input>
      <el-select
        :persistent="false"
        class="outcome"
        v-model="form.result"
        aria-label="操作结果"
        @change="find"
      >
        <el-option label="全部结果" value="all" />
        <el-option v-for="(name, key) in results" :key="key" :label="name" :value="key" />
      </el-select>
      <el-button :aria-expanded="expanded" aria-controls="audit-filters" @click="expanded = !expanded">
        <SlidersHorizontal :size="14" aria-hidden="true" />更多筛选{{
          active ? ' (' + active + ')' : ''
        }}
      </el-button>
      <el-button native-type="submit" type="primary">查询</el-button>
      <el-button @click="filterBy()">重置</el-button>
      <div id="audit-filters" v-show="expanded" class="filters">
        <label v-for="field in advanced" :key="field.key">
          {{ field.title }}
          <el-input
            v-model="form[field.key]"
            :name="'audit-' + field.key"
            :type="field.date ? 'date' : 'text'"
            :maxlength="field.key === 'target' ? 200 : 80"
            :aria-label="field.title"
            :placeholder="field.date ? '' : '精确匹配'"
            autocomplete="off"
            clearable
          />
        </label>
      </div>
    </form>
    <p v-if="error" role="alert" class="loading">
      {{ error }} <button class="link" @click="refresh">重试</button>
    </p>
    <p v-else-if="!data" class="loading" role="status">正在读取操作日志…</p>
    <template v-else>
      <div class="scroll">
        <table class="audit" aria-label="操作日志">
          <thead>
            <tr>
              <th>时间（北京）</th>
              <th>操作人</th>
              <th>动作</th>
              <th>对象</th>
              <th>结果</th>
              <th>原因 / 响应</th>
              <th>终端</th>
              <th>记录</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="r in data.items" :key="r.id">
              <td class="num">{{ timestamp(r.at) }}</td>
              <td>{{ r.username }}</td>
              <td>{{ r.action }}</td>
              <td>
                <span class="target" :title="r.target">{{ r.target }}</span>
              </td>
              <td>
                <span class="badge" :class="r.result">{{ results[r.result] }}</span>
              </td>
              <td>
                <span class="reason" :title="r.reason">{{ r.reason || '—' }}</span>
              </td>
              <td class="muted">{{ r.terminal || '—' }}</td>
              <td><button class="link" @click="detail = r">查看详情</button></td>
            </tr>
          </tbody>
        </table>
      </div>
      <p v-if="!data.total" class="loading">未找到操作记录</p>
      <div class="pager">
        <span>共 {{ data.total }} 条</span>
        <el-pagination
          small
          v-model:current-page="current"
          :page-size="20"
          :pager-count="5"
          layout="prev,pager,next"
          :total="data.total"
        />
      </div>
    </template>
  </section>
  <el-dialog
    v-if="detail"
    :model-value="true"
    width="min(690px,94vw)"
    title="操作记录"
    @close="detail = undefined"
  >
    <div class="headline">
      <strong>{{ detail.action }}</strong>
      <span class="badge" :class="detail.result">{{ results[detail.result] }}</span>
      <span class="muted">{{ timestamp(detail.at) }}（北京）</span>
    </div>
    <dl>
      <dt>操作人</dt>
      <dd>{{ detail.username }}</dd>
      <dt>对象</dt>
      <dd>{{ detail.target }}</dd>
      <dt>{{ detail.result === 'success' ? '操作原因' : '响应' }}</dt>
      <dd>{{ detail.reason || '—' }}</dd>
      <dt>终端</dt>
      <dd>{{ detail.terminal || '—' }}</dd>
      <dt>接口</dt>
      <dd>{{ detail.route || '—' }}</dd>
      <dt>请求编号</dt>
      <dd>{{ detail.requestId || '—' }}</dd>
    </dl>
    <nav v-if="fundLinks" aria-label="资金核对" class="toolbar">
      <RouterLink
        v-if="session.user?.dataProfile !== 'runtime' || session.user.role !== 'viewer'"
        class="link"
        :to="{ path: '/funds', query: { id: fundId } }"
        >查看资金申请</RouterLink
      >
      <RouterLink class="link" :to="{ path: '/ledger', query: { request: fundId } }"
        >查看资金流水</RouterLink
      >
    </nav>
    <PriceAuditTrace
      v-if="
        detail.result === 'success' &&
        detail.requestId &&
        ['新增价格数据', '修改价格数据', '批量导入价格数据', '恢复版本价格数据', '复核结算价'].includes(
          detail.action,
        ) &&
        session.can('reference.read') &&
        (session.can('reference.write') || session.can('review'))
      "
      :key="[detail.requestId, detail.action, detail.target].join('/')"
      :request-id="detail.requestId"
      :target="detail.action === '批量导入价格数据' ? '' : detail.target"
      @link="(requestId) => filterBy({ requestId })"
    />
    <section v-if="ruleUrl" aria-label="市场参数追踪">
      <h3>市场参数追踪 <el-button link @click="reloadRule">刷新</el-button></h3>
      <p v-if="ruleError" class="warn">{{ ruleError }}</p>
      <p v-else-if="!rule">正在核对市场参数…</p>
      <template v-else>
        <dl>
          <dt>{{ rule.market }} · #{{ rule.id }}</dt>
          <dd>
            {{ rule.setting === 'maxLots' ? '单笔手数上限' : '风险度预警线' }} · {{ rule.day }} ·
            {{ rule.draft ? '草稿 v' + rule.draft : '回退 #' + rule.base }}
          </dd>
          <dt>申请变更</dt>
          <dd>
            {{ formatRule(rule.prior, rule.setting) }} → {{ formatRule(rule.amount, rule.setting) }}
          </dd>
          <dt>申请人</dt>
          <dd>
            {{ rule.applicant }} · {{ timestamp(rule.submittedAt) }} · {{ rule.reason }}
            <el-button
              v-if="rule.applyRequest && rule.applyRequest !== detail.requestId"
              link
              type="primary"
              @click="filterBy({ requestId: rule.applyRequest })"
              >查看申请记录</el-button
            >
          </dd>
          <dt>复核结果</dt>
          <dd>
            {{ { pending: '待复核', approved: '已通过', rejected: '已驳回' }[rule.state] }}
            <template v-if="rule.reviewedAt">
              · {{ rule.reviewer }} · {{ timestamp(rule.reviewedAt) }} · {{ rule.note }}</template
            >
            <el-button
              v-if="rule.reviewRequest && rule.reviewRequest !== detail.requestId"
              link
              type="primary"
              @click="filterBy({ requestId: rule.reviewRequest })"
              >查看复核记录</el-button
            >
          </dd>
          <dt>模拟交易日取值</dt>
          <dd>
            {{ rule.tradeDay }} · {{ rule.activeID ? '#' + rule.activeID + ' · ' : ''
            }}{{ formatRule(rule.activeValue, rule.setting) }}
          </dd>
        </dl>
        <p class="muted">按当前模拟交易日核对已批准版本。实际采用值以委托依据或风险估值记录为准。</p>
      </template>
    </section>
    <section v-if="traceUrl" aria-label="结算执行追踪">
      <h3>结算执行追踪 <el-button link @click="reloadTrace">刷新</el-button></h3>
      <p v-if="traceError" class="warn">{{ traceError }}</p>
      <p v-else-if="!trace">正在查询原指令…</p>
      <p v-else-if="!trace.items.length">暂无关联记录</p>
      <template v-else>
        <p class="muted">收到回执后仍需核对业务结果。未决时请勿重发。</p>
        <p v-if="trace.more">仅展示最近 100 条记录</p>
        <dl v-for="row in trace.items" :key="[row.origin, row.batch, row.command].join('/')">
          <dt>{{ row.market }}<br />{{ row.day }}</dt>
          <dd>
            {{ row.origin }} {{ row.batch }} · {{ steps[row.step] || '待执行' }} ·
            <strong :class="{ warn: row.command && !row.received }">{{
              !row.command ? '未登记指令' : row.received ? '已记录回执' : '待核对回执'
            }}</strong>
            <div v-if="row.command" style="overflow-wrap: anywhere">{{ row.command }}</div>
          </dd>
        </dl>
      </template>
    </section>
    <template v-if="changes.length">
      <h3>
        {{ detail.before ? '字段变更' : '记录内容' }}<small>共 {{ changes.length }} 项</small>
      </h3>
      <table class="diff">
        <thead>
          <tr>
            <th>字段</th>
            <th v-if="detail.before">操作前</th>
            <th>{{ detail.before ? '操作后' : '内容' }}</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="item in changes" :key="item.key">
            <td>{{ item.label }}</td>
            <td v-if="detail.before" class="muted">{{ item.prev }}</td>
            <td>{{ item.next }}</td>
          </tr>
        </tbody>
      </table>
    </template>
    <p v-else-if="detail.result === 'failed'" class="warn">请核对业务数据后再决定是否重试。</p>
    <template #footer>
      <div class="toolbar end">
        <el-button @click="filterBy({ target: detail.target })">同一对象</el-button>
        <el-button v-if="detail.requestId" @click="filterBy({ requestId: detail.requestId })"
          >同一请求</el-button
        >
        <el-button type="primary" @click="detail = undefined">关闭</el-button>
      </div>
    </template>
  </el-dialog>
</template>

<style scoped>
form.phead {
  justify-content: flex-start;
  padding-block: 13px;
}
.keyword {
  flex: 1 1 260px;
  max-width: 365px;
  min-width: 0;
}
.outcome {
  width: 110px;
}
.filters {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(min(100%, 152px), 1fr));
  gap: 10px;
  width: 100%;
  padding-top: 2px;
}
.filters label {
  display: grid;
  gap: 5px;
  font-size: 12px;
  color: var(--muted);
  min-width: 0;
}
table {
  border-spacing: 0;
  width: 100%;
  text-align: left;
  font-size: 13px;
}
.audit {
  white-space: nowrap;
}
th,
td {
  padding: 2px 12px;
  border-bottom: 1px solid var(--line);
  height: 37px;
}
th {
  color: var(--muted);
  background: var(--soft);
  font-weight: 500;
}
.audit td {
  background: var(--paper);
}
.audit tr:hover td {
  background: var(--soft);
}
.audit :is(th, td):last-child {
  position: sticky;
  right: 0;
  border-left: 1px solid var(--line);
  text-align: center;
}
.reason,
.target {
  display: block;
  max-width: 236px;
  overflow: hidden;
  text-overflow: ellipsis;
}
.target {
  max-width: 185px;
}
.badge {
  display: inline-block;
  border-radius: 5px;
  padding: 1px 7px;
  font-size: 12px;
  font-weight: 500;
  line-height: 19px;
}
.success {
  color: var(--up);
  background: #e9f7f2;
}
.rejected {
  color: var(--warn);
  background: #fff4e2;
}
.failed {
  color: var(--down);
  background: #fff0f2;
}
.headline {
  display: flex;
  align-items: center;
  gap: 10px;
  flex-wrap: wrap;
}
.headline strong {
  font-size: 16px;
  color: var(--ink);
}
.headline .muted {
  font-size: 13px;
  margin-left: auto;
}
dl {
  display: grid;
  grid-template-columns: max-content 1fr;
  gap: 7px 18px;
  padding: 14px;
  background: var(--soft);
  border-radius: 8px;
  font-size: 13px;
}
dt,
small {
  color: var(--muted);
}
dd {
  margin: 0;
  overflow-wrap: anywhere;
  white-space: pre-wrap;
}
h3 {
  margin: 20px 0 8px;
  color: var(--ink);
}
small {
  margin-left: 8px;
  font-weight: 400;
}
.diff {
  table-layout: fixed;
  white-space: pre-wrap;
  overflow-wrap: anywhere;
}
.diff td {
  padding-block: 8px;
}
.diff td:last-child {
  color: var(--ink);
  font-weight: 500;
}
@media (max-width: 580px) {
  .keyword {
    flex-basis: 100%;
    max-width: none;
  }
  .filters {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
  .headline .muted {
    width: 100%;
    margin: 0;
  }
  .diff :is(th, td) {
    padding-inline: 5px;
  }
}
</style>
