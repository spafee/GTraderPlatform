<script setup lang="ts">
import { computed, ref, shallowRef, watch } from 'vue'
import { useRoute } from 'vue-router'
import { Download, RefreshCw, Search } from '@lucide/vue'
import { ElMessage } from 'element-plus'
import { timestamp } from '../format'
import { errorText } from '../api'
import { useSession } from '../session'
import TradingFunds from '../funds/TradingFunds.vue'
import { useRead } from '../useRead'
import { downloadFile } from '../shared/download'
import AccountPicker from '../shared/AccountPicker.vue'
import { type Directory } from '../accounts/directory'
import LedgerDetail from './LedgerDetail.vue'
import {
  format,
  columns,
  descend,
  events,
  kinds,
  dimensions,
  emptyQuery,
  type Row,
  type Sheet,
  type LedgerQuery,
} from './model'

const route = useRoute()
const session = useSession()
function routeFilter() {
  const f = emptyQuery(),
    q = route.query
  for (const key of ['account', 'request', 'group', 'currency', 'from', 'until'] as const) {
    if (typeof q[key] === 'string') f[key] = q[key]
  }
  f.currency = f.currency.toUpperCase()
  return f
}
const applied = shallowRef(routeFilter())
const draft = ref({ ...applied.value })
const cursors = ref<string[]>([])
const revision = ref('')
const warning = ref('')
const selected = shallowRef<Row>()
const exporting = ref(false)
const groups = useRead<Directory>(shallowRef('/api/account-directory'))
const filters = computed(() => new URLSearchParams({ ...applied.value }).toString())
const url = computed(
  () =>
    '/api/ledger?' +
    filters.value +
    (cursors.value.length ? '&cursor=' + cursors.value.at(-1) + '&revision=' + revision.value : ''),
)
const { data, error, refresh } = useRead<Sheet>(url)
const chart = computed(() => columns(data.value?.breakdown || [], applied.value.by))
function apply(query: LedgerQuery) {
  warning.value = ''
  if (query.until && query.from > query.until) {
    warning.value = '请检查交易日区间'
    return
  }
  if (query.request && !/^[1-9]\d{0,18}$/.test(query.request)) {
    warning.value = '申请编号应为正整数'
    return
  }
  if (query.currency && !/^[A-Z]{3}$/i.test(query.currency)) {
    warning.value = '请填写三位币种代码'
    return
  }
  selected.value = undefined
  applied.value = { ...query, currency: query.currency.toUpperCase() }
  draft.value = { ...applied.value }
  cursors.value = []
  revision.value = ''
  refresh()
}
function trace(request: string) {
  apply({ ...emptyQuery(), request })
}
watch(
  () => route.query,
  () => apply(routeFilter()),
)
function next() {
  if (!data.value?.next) return
  revision.value = data.value.revision
  cursors.value.push(data.value.next)
}
async function download() {
  if (!data.value?.total || exporting.value) return
  exporting.value = true
  try {
    await downloadFile(
      '/api/ledger/export?' + filters.value + '&revision=' + encodeURIComponent(data.value.revision),
      '资金流水.csv',
    )
  } catch (e) {
    ElMessage.error(errorText(e))
  } finally {
    exporting.value = false
  }
}
</script>
<template>
  <div class="stack book">
    <section class="panel">
      <TradingFunds page="ledger" />
      <form class="toolbar filters" @submit.prevent="apply(draft)">
        <AccountPicker
          v-model="draft.account"
          :label="session.user?.dataProfile === 'runtime' ? '全部内部账户' : '全部交易账户'"
        />
        <select v-model="draft.group" aria-label="流水账户组">
          <option value="">全部账户组</option>
          <option
            v-if="draft.group && !groups.data.value?.groups.some((g) => g.name === draft.group)"
            :value="draft.group"
          >
            {{ draft.group }}
          </option>
          <option v-for="g in groups.data.value?.groups" :key="g.name" :value="g.name">
            {{ g.name }}
          </option>
        </select>
        <select v-model="draft.kind" aria-label="流水业务">
          <option value="">全部业务</option>
          <option v-for="(name, key) in kinds" :key="key" :value="key">{{ name }}</option>
        </select>
        <select v-model="draft.event" aria-label="流水事件">
          <option value="">全部事件</option>
          <option v-for="(name, key) in events" :key="key" :value="key">{{ name }}</option>
        </select>
        <input
          class="currency"
          v-model.trim="draft.currency"
          maxlength="3"
          placeholder="币种"
          aria-label="流水币种"
        />
        <input
          class="request"
          v-model.trim="draft.request"
          inputmode="numeric"
          maxlength="19"
          placeholder="申请编号"
          aria-label="申请编号"
        />
        <div class="range">
          <input v-model="draft.from" type="date" aria-label="起始交易日" />至<input
            v-model="draft.until"
            type="date"
            aria-label="截止交易日"
          />
        </div>
        <el-button native-type="submit" type="primary" :icon="Search">查询</el-button>
        <el-button @click="apply(emptyQuery())">重置</el-button>
      </form>
      <p role="alert" class="negative message" v-if="warning || error">{{ warning || error }}</p>
      <div v-if="data?.totals.length" class="scroll">
        <table aria-label="按币种汇总">
          <thead>
            <tr>
              <th>币种</th>
              <th class="num">记录数</th>
              <th class="num">流入</th>
              <th class="num">流出</th>
              <th class="num">净收付</th>
              <th class="num">冻结净变化</th>
              <th class="num">费用净变化</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="t in data.totals" :key="t.currency">
              <td>
                <button class="link" @click="apply({ ...applied, currency: t.currency })">
                  {{ t.currency }}
                </button>
              </td>
              <td class="num">{{ t.count }}</td>
              <td class="num positive">{{ format(t.income) }}</td>
              <td class="num negative">{{ format(t.outflow) }}</td>
              <td class="num">{{ format(t.net, true) }}</td>
              <td class="num">{{ format(t.frozen, true) }}</td>
              <td class="num">{{ format(t.fee, true) }}</td>
            </tr>
          </tbody>
        </table>
      </div>
      <p class="message muted">
        按交易日和币种汇总。冻结与释放只影响可用资金。划拨、转账及换汇按每个账户和币种分别计入，金额仅含当前可见范围。
      </p>
    </section>
    <section v-if="chart.length" class="panel">
      <div class="phead">
        <h2>收付分布</h2>
        <div class="toolbar">
          <small class="negative">流出</small><small class="positive">流入</small>
          <select
            aria-label="汇总维度"
            :value="applied.by"
            @change="
              apply({ ...applied, by: ($event.target as HTMLSelectElement).value as LedgerQuery['by'] })
            "
          >
            <option v-for="(title, key) in dimensions" :value="key" :key="key">按{{ title }}</option>
          </select>
        </div>
      </div>
      <div class="bars scroll">
        <button v-for="t in chart" :key="t.currency + t.key" @click="apply(descend(applied, t))">
          <strong>{{ t.label }} · {{ t.currency }}</strong
          ><small>{{ t.count }} 笔</small> <span class="num">{{ format(t.outflow) }}</span><span
            class="bar"
            ><i :style="{ width: t.left }"
          /></span>
          <span class="bar plus"><i :style="{ width: t.right }" /></span
          ><span class="num">{{ format(t.income) }}</span>
        </button>
      </div>
      <p class="message muted">
        {{ data?.moreGroups ? '仅展示记录数最多的 50 组。' : '' }}同币种使用同一比例，点选一行查看明细。
      </p>
    </section>
    <section class="panel">
      <div class="phead">
        <h2>
          变动明细 <small v-if="data">{{ data.total }} 条</small>
        </h2>
        <div class="toolbar">
          <button class="icon" aria-label="刷新资金流水" @click="apply(applied)">
            <RefreshCw :size="16" />
          </button>
          <el-button
            v-if="session.can('funds.export')"
            :disabled="!data?.total"
            :icon="Download"
            :loading="exporting"
            @click="download"
            >导出流水</el-button
          >
        </div>
      </div>
      <div class="scroll">
        <table v-if="data" aria-label="资金变动明细">
          <thead>
            <tr>
              <th>流水号</th>
              <th>交易日</th>
              <th>账户</th>
              <th>币种</th>
              <th>业务</th>
              <th>事件</th>
              <th class="num">收付</th>
              <th class="num">冻结变化</th>
              <th class="num">变动后可用</th>
              <th>申请号</th>
              <th>经办人</th>
              <th>记录时间（北京）</th>
              <th class="sticky">操作</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="row in data?.items" :key="row.id">
              <td>#{{ row.id }}</td>
              <td>{{ row.day }}</td>
              <td>
                <RouterLink class="link" :to="{ name: 'funds', query: { account: row.account } }">{{
                  row.account
                }}</RouterLink>
              </td>
              <td>{{ row.currency }}</td>
              <td>{{ kinds[row.kind] }}</td>
              <td>{{ events[row.event] }}</td>
              <td class="num">{{ format(row.delta, true) }}</td>
              <td class="num">{{ format(row.heldDelta, true) }}</td>
              <td class="num">{{ format(row.availableAfter) }}</td>
              <td>
                <button class="link" @click="trace(row.request)">#{{ row.request }}</button>
              </td>
              <td>{{ row.actor }}</td>
              <td>{{ timestamp(row.at) }}</td>
              <td class="sticky"><button class="link" @click="selected = row">详情</button></td>
            </tr>
          </tbody>
        </table>
      </div>
      <div class="empty" v-if="!data?.items.length">
        {{ error ? '查询不可用' : data ? '暂无匹配流水。初始余额不计作收付。' : '正在读取资金流水…' }}
      </div>
      <div class="pager">
        <span>第 {{ cursors.length + 1 }} 页</span>
        <div class="toolbar">
          <el-button size="small" :disabled="!cursors.length" @click="cursors.pop()">上一页</el-button
          ><el-button size="small" :disabled="!data?.next" @click="next">下一页</el-button>
        </div>
      </div>
    </section>
    <LedgerDetail v-if="selected" :row="selected" @close="selected = undefined" @trace="trace" />
  </div>
</template>
<style scoped>
.filters {
  padding: var(--pad);
}
.filters .el-select {
  width: 215px;
  max-width: 100%;
}
select,
input {
  font: inherit;
  font-size: 13px;
  color: var(--ink);
  background: var(--paper);
  border: 1px solid var(--line);
  border-radius: 6px;
  height: 32px;
  padding: 4px 8px;
  min-width: 0;
  max-width: 100%;
}
select {
  max-width: 200px;
}
.range {
  display: flex;
  align-items: center;
  gap: 6px;
  font-size: 13px;
  min-width: 0;
}
input.currency {
  width: 72px;
  text-transform: uppercase;
}
.request {
  width: 112px;
}
.message {
  margin: 0;
  padding: 0 var(--pad) 14px;
  font-size: 12px;
  line-height: 1.7;
}
.scroll + .message {
  padding-top: 12px;
}
h2 {
  font-size: 15px;
  font-weight: 600;
}
h2 small {
  font-weight: 400;
  color: var(--muted);
}
table {
  border-collapse: collapse;
  font-size: 13px;
  white-space: nowrap;
  text-align: left;
  width: 100%;
}
th,
td {
  height: 37px;
  padding: 0 12px;
  border-block: 1px solid var(--line);
  background: var(--paper);
}
td:first-child,
th:first-child {
  padding-left: var(--pad);
}
th {
  font-weight: 500;
  background: var(--soft);
  color: var(--text);
}
.sticky {
  position: sticky;
  right: 0;
  box-shadow: -1px 0 var(--line);
}
.num {
  text-align: right;
  font-variant-numeric: tabular-nums;
}
tr:hover td,
.bars button:hover {
  background: var(--hi);
}
.empty {
  text-align: center;
  color: var(--muted);
  padding: 46px var(--pad);
}
.bars {
  max-height: 230px;
}
.bars button {
  display: grid;
  grid-template-columns: minmax(130px, 1.5fr) 75px 1fr 1.4fr 1.4fr 1fr;
  align-items: center;
  min-width: 680px;
  width: 100%;
  padding: 8px var(--pad);
  text-align: left;
  font-size: 13px;
  border-top: 1px solid var(--line);
  color: var(--ink);
}
.bars small {
  color: var(--muted);
}
.bars strong {
  font-weight: 500;
  overflow-wrap: anywhere;
}
.bars .num {
  padding: 0 10px;
}
.bars .num:last-child {
  text-align: left;
}
.bar {
  display: flex;
  height: 14px;
  background: var(--soft);
  justify-content: flex-end;
}
.bar i {
  background: var(--down);
  border-radius: 3px 0 0 3px;
}
.plus {
  justify-content: flex-start;
  border-left: 2px solid var(--line);
}
.plus i {
  background: var(--up);
  border-radius: 0 3px 3px 0;
}
@media (max-width: 640px) {
  .filters .el-select {
    width: 100%;
  }
  .filters select {
    flex: 1;
  }
  .range {
    width: 100%;
  }
  .range input {
    width: calc((100% - 30px) / 2);
  }
  .phead {
    padding-block: 10px;
  }
}
</style>
