<script setup lang="ts">
import { computed, reactive, shallowRef, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import { Plus, Search } from '@lucide/vue'
import { useRead } from '../useRead'
import { useSession } from '../session'
import { queueSummary } from './schedule'
import { decimalLabel } from './ledger'
import {
  portfolioEndpoint,
  canSelect,
  canPlan,
  streamStates,
  pageSize,
  validLedger,
  type Ledger,
  type Portfolio,
} from './portfolio'
import VersionReport from './VersionReport.vue'
import PortfolioDialog from './PortfolioDialog.vue'
import ScheduleDialog from './ScheduleDialog.vue'
import type { Snapshot } from './schedule'

const session = useSession()
const register = computed(() => session.can('settlement.write') && session.can('platform.run'))
const correct = computed(() => session.can('settlement.correct'))
const route = useRoute()
const router = useRouter()
const read = (key: string) => (typeof route.query[key] === 'string' ? route.query[key] : '')
const applied = computed(() => ({
  market: read('pfMarket'),
  account: read('pfAccount'),
  product: read('pfProduct'),
  contract: read('pfContract'),
  day: read('pfDay'),
}))
const draft = reactive({ ...applied.value })
const page = computed(() => (/^[1-9]\d{0,7}$/.test(read('pfPage')) ? Number(read('pfPage')) : 1))
const url = computed(() => {
  const query = new URLSearchParams({ page: String(page.value) })
  for (const [key, value] of Object.entries(applied.value)) if (value) query.set(key, value)
  return portfolioEndpoint + '?' + query
})
const { data, error, refresh } = useRead<Portfolio>(url)
const valid = computed(() => {
  const v = data.value
  if (
    !v ||
    !Number.isSafeInteger(v.total) ||
    !Array.isArray(v.items) ||
    v.items.length > pageSize ||
    !v.items.every(validLedger) ||
    new Set(v.items.map((r) => r.stream)).size !== v.items.length
  )
    return
  return v
})
const reporting = shallowRef<Ledger>()
const picked = shallowRef<Ledger[]>([])
const modal = shallowRef<Ledger[]>()
const planning = shallowRef<Ledger[]>()
const candidate = computed(() => planning.value?.[0])
const reference = useRead<Snapshot>(
  computed(() =>
    candidate.value
      ? '/api/market-schedule?' + new URLSearchParams({ market: candidate.value.stream })
      : '',
  ),
)
const selectedMarket = computed(() => {
  const snapshot = reference.data.value
  if (snapshot && snapshot.market === candidate.value?.stream)
    return snapshot.markets.find((m) => m.market === snapshot.market)
})
const forPlans = computed(
  () => picked.value.length > 0 && picked.value.every((row) => canPlan(row, picked.value[0])),
)
function canPick(row: Ledger) {
  return (
    (register.value && canPlan(row, picked.value[0])) ||
    (correct.value && canSelect(row, picked.value[0]))
  )
}
const checked = (row: Ledger) => picked.value.some((item) => item.stream === row.stream)
function toggle(row: Ledger) {
  if (checked(row)) picked.value = picked.value.filter((item) => item.stream !== row.stream)
  else if (canPick(row)) picked.value = [...picked.value, row]
}
watch(url, () => {
  Object.assign(draft, applied.value)
  picked.value = []
  modal.value = undefined
  planning.value = undefined
})
function selectPage(n: number, criteria = applied.value) {
  picked.value = []
  const query = {
    schedule: '1',
    portfolio: '1',
    pfMarket: criteria.market.toUpperCase() || undefined,
    pfAccount: criteria.account || undefined,
    pfProduct: criteria.product.toUpperCase() || undefined,
    pfContract: criteria.contract.toUpperCase() || undefined,
    pfDay: criteria.day || undefined,
    pfPage: n === 1 ? undefined : String(n),
  }
  if (router.resolve({ query }).fullPath === route.fullPath) refresh()
  else void router.replace({ query })
}
function reset() {
  Object.assign(draft, { market: '', account: '', product: '', contract: '', day: '' })
  selectPage(1, draft)
}
function close(reload: boolean) {
  const created = modal.value?.length === 0
  modal.value = undefined
  planning.value = undefined
  if (!reload) return
  picked.value = []
  if (created) reset()
  else refresh()
}
function ledgerPath(row: Ledger, revisions = false) {
  return {
    path: '/rollover',
    query: {
      ...route.query,
      portfolio: undefined,
      stream: row.stream,
      revisions: revisions ? '1' : undefined,
      day: revisions ? applied.value.day || row.day || undefined : undefined,
    },
  }
}
</script>
<template>
  <div class="stack portfolio">
    <section class="panel">
      <div class="phead">
        <h2>组合账簿<small>每个市场、账户与合约独立结算</small></h2>
        <div class="toolbar">
          <el-button v-if="register" :disabled="!forPlans" @click="planning = picked"
            >批量计划{{ forPlans ? ' · ' + picked.length : '' }}</el-button
          >
          <el-button v-if="correct" :disabled="!picked.length || forPlans" @click="modal = picked"
            >批量改价{{ picked.length && !forPlans ? ' · ' + picked.length : '' }}</el-button
          >
          <el-button v-if="register" :icon="Plus" type="primary" @click="modal = []">登记账簿</el-button>
        </div>
      </div>
      <form class="filters" @submit.prevent="selectPage(1, draft)">
        <label>市场<input v-model.trim="draft.market" placeholder="全部" maxlength="24" /></label>
        <label
          >账户<input v-model.trim="draft.account" placeholder="全部" maxlength="18" inputmode="numeric"
        /></label>
        <label>品种<input v-model.trim="draft.product" placeholder="全部" maxlength="24" /></label>
        <label>合约<input v-model.trim="draft.contract" placeholder="全部" maxlength="24" /></label>
        <label>结算日<input v-model="draft.day" type="date" /></label>
        <div class="toolbar">
          <el-button :icon="Search" native-type="submit" type="primary" plain>查询</el-button
          ><el-button @click="reset">清空</el-button>
        </div>
      </form>
      <p class="note">
        {{
          applied.day
            ? applied.day + ' · 按当日结算单查询。'
            : '显示各账簿最新已上场结算单。指定结算日后可查看账户合计。'
        }}
        <template v-if="register">同一市场合约的已登记账簿可批量申请计划。</template>
        <template v-if="correct"
          >勾选本页同一市场、合约与结算日的已上场账簿，可批量更正结算价。调仓请逐户办理。</template
        >
      </p>
      <template v-if="valid">
        <div class="scroll" tabindex="0">
          <table aria-label="组合账簿明细" class="ledgers">
            <thead>
              <tr>
                <th v-if="correct || register">选择</th>
                <th>市场</th>
                <th>账户</th>
                <th>品种 / 合约</th>
                <th>状态</th>
                <th>当前待上场</th>
                <th>结算日</th>
                <th class="numeric">结存（手）</th>
                <th>币种</th>
                <th class="numeric">分配本金</th>
                <th class="numeric">结算余额</th>
                <th class="numeric">保证金</th>
                <th class="numeric">日结可用</th>
                <th>账簿编号</th>
                <th>操作</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="item in valid.items" :key="item.stream" :class="{ picked: checked(item) }">
                <td v-if="correct || register">
                  <input
                    type="checkbox"
                    :aria-label="'选择账簿 ' + item.stream"
                    :checked="checked(item)"
                    :disabled="!canPick(item)"
                    @change="toggle(item)"
                  />
                </td>
                <td>{{ item.market }}</td>
                <td class="code">{{ item.account }}</td>
                <td>
                  {{ item.product }} / <b>{{ item.contract }}</b>
                </td>
                <td
                  :class="{
                    positive: item.state === 'published',
                    negative: item.state === 'frozen',
                    warn: ['pending', 'prepared', 'verifying'].includes(item.state),
                  }"
                >
                  {{ streamStates[item.state] }}
                </td>
                <td>
                  <template v-if="item.backlog">
                    <span :class="{ warn: item.backlog.count >= item.backlog.limit }">{{
                      queueSummary(item.backlog)
                    }}</span>
                    <div v-if="item.backlog.oldest">最早 {{ item.backlog.oldest }}</div>
                  </template>
                  <template v-else>—</template>
                </td>
                <td>
                  <button
                    class="link"
                    v-if="
                      item.state === 'published' &&
                      item.day &&
                      item.version &&
                      session.can('report.read')
                    "
                    @click="reporting = item"
                  >
                    {{ item.day }} · V{{ item.version }}</button
                  ><template v-else
                    >{{ item.day || '—' }}{{ item.version ? ' · V' + item.version : '' }}</template
                  >
                </td>
                <td class="numeric">{{ decimalLabel(item.position) }}</td>
                <td>{{ item.currency }}</td>
                <td class="numeric">{{ decimalLabel(item.allocation) }}</td>
                <td class="numeric">{{ decimalLabel(item.balance) }}</td>
                <td class="numeric">{{ decimalLabel(item.margin) }}</td>
                <td class="numeric">{{ decimalLabel(item.available) }}</td>
                <td>{{ item.stream }}</td>
                <td>
                  <div class="toolbar">
                    <router-link :to="ledgerPath(item)" class="link">调度</router-link>
                    <router-link :to="ledgerPath(item, true)" class="link">更正</router-link>
                  </div>
                </td>
              </tr>
            </tbody>
          </table>
        </div>
        <p v-if="!valid.items.length" class="empty">当前筛选范围没有账簿</p>
        <div class="pager" v-if="valid.total">
          <span>共 {{ valid.total }} 个账簿 · 每页 {{ pageSize }} 条</span>
          <el-pagination
            size="small"
            :current-page="page"
            :page-size="pageSize"
            layout="prev,pager,next"
            :pager-count="5"
            :total="valid.total"
            @current-change="selectPage($event)"
          />
        </div>
      </template>
      <p v-else class="empty" role="status">
        {{ error || (data ? '账簿数据不完整，请刷新核对' : '正在读取组合账簿…') }}
      </p>
    </section>
    <section v-if="valid && applied.day && valid.totals?.length" class="panel">
      <div class="phead">
        <h2>
          账户合计<small>{{ applied.day }} · 全部筛选结果，分币种汇总</small>
        </h2>
      </div>
      <div class="scroll summary" tabindex="0">
        <table aria-label="组合账簿账户合计">
          <thead>
            <tr>
              <th>账户</th>
              <th>币种</th>
              <th class="numeric">分配本金</th>
              <th class="numeric">结算余额</th>
              <th class="numeric">保证金</th>
              <th class="numeric">日结可用</th>
              <th>上场情况</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="total in valid.totals" :key="total.account + '-' + total.currency">
              <td class="code">{{ total.account }}</td>
              <td>{{ total.currency }}</td>
              <td class="numeric">{{ decimalLabel(total.allocation) }}</td>
              <td
                v-for="value in ['balance', 'margin', 'available'] as const"
                :key="value"
                class="numeric"
              >
                {{ total.complete === true ? decimalLabel(total[value]) : '不可用' }}
              </td>
              <td :class="{ warn: !total.complete }">
                {{ total.complete === true ? '全部已上场' : '缺少已确认账单' }}
              </td>
            </tr>
          </tbody>
        </table>
      </div>
    </section>
    <ScheduleDialog
      v-if="planning && selectedMarket"
      :dialog="{ kind: 'new' }"
      :market="selectedMarket"
      :versions="[]"
      :ledger="candidate"
      :batch="planning"
      :access="{
        username: session.user?.username ?? '',
        execute: register,
        review: false,
        connected: !!reference.data.value?.connected,
      }"
      @close="close"
    />
    <el-dialog
      v-else-if="planning"
      :model-value="true"
      title="批量申请计划"
      width="min(480px,96vw)"
      @close="close(false)"
    >
      <p role="status">
        {{
          reference.error.value ||
          (reference.data.value ? '账簿日历不可用，请关闭并刷新核对。' : '正在读取交易日历…')
        }}
      </p></el-dialog
    >
    <VersionReport v-if="reporting" :row="reporting" @close="reporting = undefined" />
    <PortfolioDialog v-if="modal" :rows="modal" @close="close" />
  </div>
</template>
<style scoped>
@import '../operations/table.css';
.portfolio {
  font-size: 13px;
  color: var(--text);
}
.phead {
  padding-block: 10px;
}
.filters {
  display: grid;
  grid-template-columns: 1fr 1.4fr 1fr 1.2fr 1.2fr auto;
  gap: 10px;
  padding: 5px var(--pad) 12px;
  align-items: end;
}
.filters label {
  display: grid;
  gap: 5px;
  font-size: 12px;
  min-width: 0;
}
.filters input {
  background: var(--paper);
  border: 1px solid var(--el-border-color);
  border-radius: 7px;
  color: var(--ink);
  padding: 0 8px;
  min-height: 32px;
  min-width: 0;
  width: 100%;
}
input[type='checkbox'] {
  accent-color: var(--accent);
}
.note {
  padding: 0 var(--pad) 10px;
  font-size: 12px;
  color: var(--muted);
  line-height: 1.6;
}
.scroll :is(td, th) {
  padding-inline: 10px;
}
.ledgers :is(td, th):last-child {
  position: sticky;
  right: 0;
  background: var(--paper);
  box-shadow: -1px 0 var(--line);
}
.ledgers th:last-child {
  background: var(--soft);
}
.ledgers .picked td {
  background: var(--hi);
}
.ledgers .link {
  text-decoration: none;
}
.summary {
  max-height: 420px;
}
.summary th {
  position: sticky;
  top: 0;
}
@media (max-width: 1150px) {
  .filters {
    grid-template-columns: repeat(3, minmax(0, 1fr));
  }
}
@media (max-width: 720px) {
  .filters {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
  .filters .toolbar {
    gap: 5px;
  }
  .filters .el-button {
    padding: 6px 8px;
  }
}
</style>
