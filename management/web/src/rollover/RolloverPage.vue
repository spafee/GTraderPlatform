<script setup lang="ts">
import BusinessRows from '../BusinessRows.vue'
import { computed, shallowRef, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import { RefreshCw, LockKeyhole, CheckCircle2, CalendarDays } from '@lucide/vue'
import { useSession } from '../session'
import { useRead } from '../useRead'
import { useLiveRefresh } from '../live'
import BookLine from './BookLine.vue'
import RollDialog from './RollDialog.vue'
import SchedulePage from './SchedulePage.vue'
import FamilyClosing from './FamilyClosing.vue'
import PortfolioPage from './PortfolioPage.vue'
import {
  states,
  dayTypes,
  followingDay,
  inNewYork,
  rollChecks,
  type Dialog,
  type Overview,
  type Plan,
} from './model'

defineProps<{ admin: boolean; page: string }>()
const session = useSession()
const writable = computed(() => session.can('settlement.write'))
const route = useRoute()
const router = useRouter()
const focus = computed(() => (typeof route.query.id === 'string' ? route.query.id : ''))
function resetFocus() {
  if (focus.value) void router.replace({ query: { ...route.query, id: undefined } })
}
const market = shallowRef('SIMX')
const independent = computed(() => market.value === 'SIMX')
const current = shallowRef(1)
const dialog = shallowRef<Dialog>()
const samples = shallowRef<string[]>([])
const runtime = session.user?.dataProfile === 'runtime'
const scheduled = computed(() => !focus.value && route.query.schedule === '1')
const families = computed(() => scheduled.value && route.query.families === '1')
const portfolio = computed(() => scheduled.value && route.query.portfolio === '1')
const revisions = computed(() => scheduled.value && !portfolio.value && route.query.revisions === '1')
const scheduleQuery = computed(() => ({
  ...route.query,
  schedule: '1',
  portfolio: undefined,
  families: undefined,
  revisions: undefined,
  task: undefined,
  targetId: undefined,
  desk: undefined,
  id: undefined,
}))
const portfolioQuery = computed(() => ({
  ...scheduleQuery.value,
  portfolio: '1',
  stream: undefined,
  day: undefined,
}))
const canViewSchedule = computed(() => session.can('rates.read'))
const schedulePage = shallowRef<InstanceType<typeof SchedulePage>>()
const url = computed(() =>
  scheduled.value || runtime
    ? ''
    : '/api/rollover?' +
      new URLSearchParams({
        ...(focus.value ? { id: focus.value } : {}),
        market: market.value,
        page: String(current.value),
        size: '10',
      }),
)
const { data, error, refresh } = useRead<Overview>(url, true)
const basis = computed(() => data.value?.basis)
const checks = computed(() => (data.value ? rollChecks(data.value) : []))
const dates = computed(() => {
  const s = data.value
  if (!s) return []
  const b = s.basis
  return [
    ['自然日期', s.naturalDay, '市场当地'],
    ['系统业务日期', s.businessDay, '管理样本'],
    ['交易所交易日期', b.day, independent.value ? '独立市场' : '管理样本基准日'],
    ['账户交易日期', b.accountDay, b.account || '无独立账本'],
    ['结算日期', b.settlementDay, '当日已核验结算单'],
  ]
})
const newDay = computed(() => {
  const last = basis.value?.calendar.at(-1)
  return last ? followingDay(last.day) : ''
})
watch(data, (s) => {
  if (s) samples.value = s.samples
})
watch(market, () => {
  if (market.value !== 'SIMX') resetFocus()
})
watch(focus, (id) => {
  if (id) market.value = 'SIMX'
})
watch([market, focus, scheduled], () => {
  current.value = 1
  dialog.value = undefined
})
useLiveRefresh(() => {
  if (scheduled.value) schedulePage.value?.reload()
  else if (!dialog.value) refresh()
})
function close(changed: boolean) {
  if (changed && dialog.value?.mode === 'plan') resetFocus()
  dialog.value = undefined
  if (changed) current.value = 1
  refresh()
}
function reviewable(item: Plan) {
  return item.state === 'pending' && item.proposer !== session.user?.username && session.can('review')
}
</script>

<template>
  <nav class="toolbar switcher" aria-label="交易日管理">
    <router-link
      to="/rollover"
      :aria-current="scheduled ? 'false' : 'page'"
      :class="['btn', { primary: !scheduled }]"
      >日期与开账</router-link
    >
    <router-link
      v-if="canViewSchedule"
      :to="{
        path: '/rollover',
        query: { schedule: '1', families: '1', day: route.query.pfDay || route.query.day },
      }"
      :aria-current="families ? 'page' : 'false'"
      :class="['btn', { primary: families }]"
      >主子账户结算</router-link
    >
    <router-link
      v-if="canViewSchedule"
      :to="{ path: '/rollover', query: portfolioQuery }"
      :aria-current="portfolio ? 'page' : 'false'"
      :class="['btn', { primary: portfolio }]"
      >组合账簿</router-link
    >
    <router-link
      v-if="canViewSchedule"
      :to="{ path: '/rollover', query: scheduleQuery }"
      :aria-current="scheduled && !families && !portfolio && !revisions ? 'page' : 'false'"
      :class="['btn', { primary: scheduled && !families && !portfolio && !revisions }]"
      >分市场调度</router-link
    >
    <router-link
      v-if="canViewSchedule"
      :to="{ path: '/rollover', query: { ...scheduleQuery, revisions: '1' } }"
      :aria-current="revisions ? 'page' : 'false'"
      :class="['btn', { primary: revisions }]"
      >结算更正</router-link
    >
  </nav>
  <p v-if="scheduled && !canViewSchedule" class="panel empty" role="alert">
    查看分市场调度需要费率读取权限。可返回「日期与开账」核对交易日。
  </p>
  <FamilyClosing v-else-if="families" :key="String(route.query.day)" />
  <PortfolioPage v-else-if="portfolio" />
  <SchedulePage
    v-else-if="scheduled"
    :key="String(route.query.task) + '/' + String(route.query.targetId) + '/' + String(route.query.desk)"
    ref="schedulePage"
    :revisions="revisions"
    :initial-market="market.replace(/^sample:/, '')"
  />
  <div v-else-if="runtime" class="stack">
    <BusinessRows page="rollover" />
    <BusinessRows page="settlement" title="交易账户期初与余额" />
    <p class="panel empty">开账、排程和复核请使用分市场调度。未配置市场时不能发起日切。</p>
  </div>
  <div v-else class="stack rolls">
    <section class="panel">
      <div class="phead">
        <div class="toolbar">
          <label for="roll-market">交易市场</label>
          <select id="roll-market" v-model="market">
            <option value="SIMX">SIMX · 独立模拟</option>
            <option v-for="m in samples" :key="m" :value="'sample:' + m">{{ m }} · 管理样本</option>
          </select>
          <el-button aria-label="刷新日期状态" :icon="RefreshCw" @click="refresh" />
          <template v-if="focus"
            ><span>申请 #{{ focus }}</span
            ><button type="button" class="link" @click="resetFocus">清除定位</button></template
          >
        </div>
        <div class="toolbar">
          <router-link v-if="independent" class="link" to="/release">核对平台结算</router-link>
          <router-link v-else-if="session.can('reference.read')" class="link" to="/calendar"
            >维护交易日历</router-link
          >
          <el-button
            v-if="independent && writable"
            type="primary"
            :icon="CalendarDays"
            :disabled="!data || !!data.blocked || data.active"
            @click="dialog = { mode: 'plan' }"
            >申请切换</el-button
          >
        </div>
      </div>
      <template v-if="data && basis">
        <dl class="dates num" aria-label="五类日期">
          <div v-for="[name, value, detail] in dates" :key="name">
            <dt>{{ name }}</dt>
            <dd>{{ value || '不可用' }}</dd>
            <dd class="muted">{{ detail }}</dd>
          </div>
        </dl>
        <div class="clock num">
          <span>{{ basis.zone }}　{{ data.local.replace('T', ' ') }}</span>
          <span>UTC　{{ data.utc.slice(0, -1).replace('T', ' ') }}</span>
        </div>
      </template>
      <div v-else class="empty" role="status">{{ error || '正在核对日期与结算截止…' }}</div>
    </section>
    <template v-if="data && basis">
      <div class="grid">
        <section class="panel">
          <div class="phead">
            <h2>切换前检查</h2>
            <span :class="['status', data.blocked ? 'hold' : 'ok']">
              <component :is="data.blocked ? LockKeyhole : CheckCircle2" :size="14" />
              {{ data.blocked ? '冻结' : data.active ? '已有计划' : '可申请' }}
            </span>
          </div>
          <div class="scroll">
            <table aria-label="切换检查">
              <thead>
                <tr>
                  <th>检查项</th>
                  <th>状态</th>
                  <th>依据</th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="check in checks" :key="check.name">
                  <td>{{ check.name }}</td>
                  <td :class="check.ok ? 'ok' : 'hold'">{{ check.ok ? '通过' : '冻结' }}</td>
                  <td class="wrap">{{ check.detail }}</td>
                </tr>
              </tbody>
            </table>
          </div>
          <p v-if="data.blocked" class="note hold">{{ data.blocked }}。切换冻结。</p>
          <div v-if="basis.opening || basis.closing" class="books">
            <BookLine v-if="basis.opening" :book="basis.opening" :title="basis.day + ' 开账快照'" />
            <BookLine v-if="basis.closing" :book="basis.closing" :title="basis.day + ' 结算快照'" />
          </div>
        </section>
        <section class="panel">
          <div class="phead">
            <h2>{{ independent ? '独立市场日历' : '样本交易日历' }}</h2>
            <el-button
              v-if="independent && writable && newDay"
              :disabled="data.active"
              size="small"
              @click="dialog = { mode: 'calendar', entry: { day: newDay, kind: 'workday', version: 0 } }"
              >新增日期</el-button
            >
          </div>
          <div class="scroll calendar">
            <table aria-label="市场日历">
              <thead>
                <tr>
                  <th>日期</th>
                  <th>类型</th>
                  <th>相对交易日</th>
                  <th v-if="independent && writable">操作</th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="d in basis.calendar" :key="d.day" :class="{ today: d.day === basis.day }">
                  <td>{{ d.day }}</td>
                  <td>{{ dayTypes[d.kind] }}</td>
                  <td>
                    {{
                      d.day === basis.day
                        ? '当前'
                        : d.day === basis.previous
                          ? '上一交易日'
                          : d.day === basis.next
                            ? '下一交易日'
                            : '—'
                    }}
                  </td>
                  <td v-if="independent && writable">
                    <button
                      v-if="d.day > basis.day"
                      class="link"
                      :disabled="data.active"
                      @click="dialog = { mode: 'calendar', entry: d }"
                    >
                      修改</button
                    ><span v-else class="muted">锁定</span>
                  </td>
                </tr>
              </tbody>
            </table>
            <p v-if="!basis.calendar.length" class="empty">暂无日历记录</p>
          </div>
          <p class="note muted">
            {{
              independent
                ? '纽约市场独立模拟。遇休市顺延，日历断档时冻结。已有待复核或待执行计划时日历锁定。'
                : '仅展示管理样本基准日前后 30 天的日历，不能据此切换交易日。'
            }}
          </p>
        </section>
      </div>
      <section v-if="independent" class="panel">
        <div class="phead">
          <h2>切换记录与复核</h2>
          <span class="muted">以下时间均为纽约当地时间</span>
        </div>
        <div class="scroll">
          <table aria-label="交易日切换记录">
            <thead>
              <tr>
                <th>编号</th>
                <th>交易日 → 开账日</th>
                <th>执行计划</th>
                <th>状态</th>
                <th>申请人</th>
                <th>复核人</th>
                <th>执行人</th>
                <th>执行时间</th>
                <th class="sticky">操作</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="item in data.items" :key="item.id">
                <td>#{{ item.id }}</td>
                <td>{{ item.basis.day }} → {{ item.basis.next }}</td>
                <td>{{ item.scheduledAt ? inNewYork(item.scheduledAt) : '复核后立即执行' }}</td>
                <td :class="item.state === 'done' ? 'ok' : item.state === 'frozen' ? 'hold' : ''">
                  {{ states[item.state] }}
                </td>
                <td>{{ item.proposer }}</td>
                <td>{{ item.reviewer || '—' }}</td>
                <td>{{ item.executor || '—' }}</td>
                <td>{{ item.executedAt ? inNewYork(item.executedAt) : '—' }}</td>
                <td class="sticky">
                  <button class="link" @click="dialog = { mode: 'detail', item }">
                    {{ reviewable(item) ? '复核' : '详情' }}
                  </button>
                </td>
              </tr>
            </tbody>
          </table>
        </div>
        <div v-if="!data.items?.length" class="empty">暂无切换记录</div>
        <div v-if="(data.total ?? 0) > 10" class="pager">
          <span>共 {{ data.total }} 条</span>
          <el-pagination
            v-model:current-page="current"
            :total="data.total"
            :page-size="10"
            layout="prev,pager,next"
            :pager-count="5"
            size="small"
          />
        </div>
      </section>
      <p v-if="independent" class="muted">
        切换只更新 SIMX 日期与独立账户开账快照。管理样本、系统业务日期和交易权限均保持不变。
      </p>
      <RollDialog v-if="dialog" :dialog="dialog" :data="data" @close="close" />
    </template>
  </div>
</template>

<style scoped>
@import '../operations/table.css';
.switcher {
  margin-bottom: var(--gap);
}
.rolls {
  font-size: 13px;
  color: var(--text);
  line-height: 1.55;
  overflow-wrap: anywhere;
}
.phead {
  padding-block: 10px;
}
select {
  border: 1px solid #d9e1ec;
  border-radius: 7px;
  height: 33px;
  padding-inline: 9px;
  color: var(--ink);
  background: var(--paper);
  max-width: 100%;
}
.dates {
  display: grid;
  grid-template-columns: repeat(5, minmax(0, 1fr));
  padding: 8px var(--pad) 16px;
  gap: 14px;
}
.dates div {
  border-left: 1px solid var(--line);
  padding-left: 18px;
}
.dates div:first-child {
  padding: 0;
  border: 0;
}
.dates dd {
  margin: 0;
  font-size: 12px;
}
.dates dd:first-of-type {
  color: var(--ink);
  font-size: clamp(16px, 1.35vw, 22px);
  font-weight: 600;
  margin: 3px 0;
}
.dates div:nth-child(3) dd:first-of-type {
  color: var(--accent);
}
.clock {
  border-top: 1px solid var(--line);
  padding: 9px var(--pad);
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 4px 24px;
  color: var(--muted);
  font-size: 12px;
}
.grid {
  display: grid;
  grid-template-columns: minmax(0, 1.15fr) minmax(0, 1fr);
  gap: var(--gap);
}
.status {
  display: inline-flex;
  align-items: center;
  gap: 5px;
}
.hold {
  color: #925114;
}
.ok {
  color: #087762;
}
.scroll .wrap {
  white-space: normal;
  min-width: 135px;
  padding-block: 7px;
}
.calendar {
  max-height: 320px;
}
.today {
  color: var(--accent);
  font-weight: 600;
  background: #f3f7ff;
}
.note {
  margin: 0;
  padding: 12px var(--pad);
  font-size: 12px;
}
.books {
  display: grid;
  gap: 8px;
  padding: 12px var(--pad);
}
.sticky {
  position: sticky;
  right: 0;
  border-left: 1px solid var(--line);
}
td.sticky {
  background: var(--paper);
}
.link:disabled {
  color: var(--muted);
  cursor: default;
}
@media (max-width: 1120px) {
  .grid {
    grid-template-columns: minmax(0, 1fr);
  }
}
@media (max-width: 840px) {
  .dates {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
  .dates div {
    border: none;
    padding: 0;
  }
}
</style>
