<script setup lang="ts">
import { shallowRef, computed, watch, onUnmounted, defineAsyncComponent } from 'vue'
import { useRouter } from 'vue-router'
import { Download, Plus, CalendarDays, RefreshCw, Search, ShieldAlert, ChartColumn } from '@lucide/vue'
import { ElMessage } from 'element-plus'
import { useSession } from './session'
import { managedGroups } from './permissions'
import { statuses, statusLabel, type Account, type PortfolioView } from './types'
import { useRead } from './useRead'
import { normalizeGroups, type Directory } from './accounts/directory'
import { money, timestamp } from './format'
import { usePortfolio } from './accounts/usePortfolio'
import AccountTable from './accounts/AccountTable.vue'
import AccountDetail from './accounts/AccountDetail.vue'
import EditorDialog from './accounts/EditorDialog.vue'
import OperationsSummary from './OperationsSummary.vue'
import MetricsStrip from './charts/MetricsStrip.vue'
import DistributionPanel from './charts/DistributionPanel.vue'
const TrendPanel = defineAsyncComponent(() => import('./charts/TrendPanel.vue'))
const props = defineProps<{ page: PortfolioView; admin: boolean }>()
const router = useRouter()
const session = useSession()
const directory = useRead<Directory>(shallowRef(props.page === 'home' ? '' : '/api/account-directory'))
const groups = computed(() => normalizeGroups(directory.data.value))
const writableGroups = computed(() => managedGroups(session.user, groups.value))
const visibleGroups = computed(() =>
  Array.from(new Set([...groups.value, ...(data.value?.groups.map((item) => item.group) ?? [])])),
)
const {
  data,
  error,
  refresh,
  keyword,
  find,
  status,
  group,
  selectedID,
  selected,
  alertOnly,
  sort,
  dir,
  current,
  size,
  days,
  sortBy,
  reset,
  open,
  download,
  exporting,
} = usePortfolio(props.page)
const edit = shallowRef<Account | null>(),
  drawer = shallowRef(false)
const home = props.page === 'home',
  stats = props.page === 'stats',
  accounts = props.page === 'accounts'
const profit = shallowRef(false)
const chartPage = home || stats
const narrow = window.matchMedia('(max-width: 1100px)')
const small = shallowRef(narrow.matches)
function changeSize() {
  small.value = narrow.matches
  drawer.value = false
}
narrow.addEventListener('change', changeSize)
onUnmounted(() => narrow.removeEventListener('change', changeSize))
const lookup = shallowRef(keyword.value)
watch(keyword, (v) => (lookup.value = v))
function search() {
  lookup.value = lookup.value.trim()
  find(lookup.value)
}
function clear() {
  reset()
  lookup.value = ''
}
function choose(row: Account) {
  open(row)
  if (accounts && small.value) drawer.value = true
}
function saved(row: Account) {
  const isNew = !edit.value
  edit.value = undefined
  selectedID.value = row.id
  if (isNew) {
    router.replace({ name: 'accounts', query: { id: row.id } }).then((failure) => {
      if (failure) refresh()
    })
  } else refresh()
  ElMessage.success('离线配置已保存，版本 V' + row.version)
}
function goGroup(g: string) {
  router.push({ name: 'stats', query: { group: g } })
}
const title = computed(() =>
  home ? '账户概览' : stats ? '账户资金明细' : accounts ? '账户列表' : '账户风险度',
)
</script>
<template>
  <Teleport to="#page-tools" defer>
    <RouterLink class="btn optional" to="/calendar" v-if="home && data && session.can('reference.read')"
      ><CalendarDays :size="15" />{{ data.tradingDay }}</RouterLink
    >
    <RouterLink v-if="home" class="btn primary" to="/stats"
      ><ChartColumn :size="16" />资金统计</RouterLink
    >
    <template v-else>
      <RouterLink
        v-if="page === 'risk' && session.can('risk.read')"
        class="btn primary"
        to="/risk-control"
        >查看风险处置</RouterLink
      >
      <RouterLink
        class="btn"
        v-if="stats && session.can('funds.read')"
        :to="{ name: 'ledger', query: { group: group || undefined, currency: 'CNY' } }"
        >查看资金流水</RouterLink
      >
      <el-button
        v-if="session.can('accounts.export')"
        :disabled="!data?.total"
        :loading="exporting"
        @click="download"
        ><Download :size="15" />导出明细</el-button
      >
      <el-button v-if="accounts && admin && writableGroups.length" type="primary" @click="edit = null"
        ><Plus :size="16" />新增账户</el-button
      >
    </template>
  </Teleport>
  <div class="stack">
    <div v-if="!home" class="toolbar filters">
      <form v-if="!stats" @submit.prevent="search" role="search" class="searchbox">
        <el-input
          v-model="lookup"
          clearable
          placeholder="账户名称或编号…"
          aria-label="账户名称或编号"
          name="filter"
          maxlength="40"
          autocomplete="off"
          @clear="find('')"
        >
          <template #append
            ><button aria-label="查询账户" type="submit"><Search :size="16" /></button
          ></template>
        </el-input>
      </form>
      <el-select
        v-model="group"
        placeholder="全部账户组"
        aria-label="账户组"
        clearable
        :value-on-clear="''"
        style="width: 145px"
      >
        <el-option v-for="g in visibleGroups" :key="g" :value="g" />
      </el-select>
      <el-select
        v-if="accounts"
        v-model="status"
        placeholder="全部账户状态"
        aria-label="交易权限"
        clearable
        :value-on-clear="''"
        style="width: 142px"
      >
        <el-option v-for="s in statuses" :key="s" :value="s" :label="statusLabel(s)" />
      </el-select>
      <el-checkbox v-if="page === 'risk'" v-model="alertOnly">仅预警账户 · 风险度 ≥ 65%</el-checkbox>
      <button class="link" @click="clear">重置</button>
      <span class="grow"></span>
      <button class="icon" title="刷新数据" aria-label="刷新数据" @click="refresh">
        <RefreshCw :size="16" />
      </button>
    </div>
    <p v-if="directory.error.value" role="alert" class="negative">
      账户组读取失败 <button class="link" @click="directory.refresh">重试</button>
    </p>
    <div v-if="error" class="panel loading" role="alert">
      {{ error }} <button class="link" @click="refresh">重试</button>
    </div>
    <p v-else-if="!data" class="loading" role="status">正在读取账户数据…</p>
    <template v-else>
      <template v-if="chartPage && data.total">
        <MetricsStrip :summary="data.summary" :trend="data.trend" />
        <OperationsSummary v-if="home" />
        <div class="visuals">
          <TrendPanel
            v-model:profit="profit"
            :trend="data.trend"
            :days="days"
            :stats="stats"
            @range="days = $event"
          />
          <DistributionPanel
            :groups="data.groups"
            :stats="stats"
            :items="stats && group ? data.items : undefined"
            @select="goGroup"
            @account="(id) => router.push({ name: 'accounts', query: { id } })"
          />
        </div>
      </template>
      <div :class="accounts && selected && !small ? 'with-detail' : ''">
        <section class="panel">
          <div class="phead">
            <h2>
              {{ title }} <small>{{ data.total }} 户 · CNY</small>
            </h2>
            <div class="toolbar">
              <RouterLink class="link warn" v-if="data.alertCount && home" to="/risk"
                ><ShieldAlert :size="15" />{{ data.alertCount }} 户预警</RouterLink
              >
              <RouterLink v-if="home" class="link optional" to="/accounts">全部账户</RouterLink>
              <span v-else-if="data.total" class="muted num total"
                >筛选权益　{{ money(data.summary.equity) }}</span
              >
            </div>
          </div>
          <AccountTable
            :view="page"
            :items="data.items"
            :sort="sort"
            :dir="dir"
            :selected="accounts && !small ? selected?.id : undefined"
            @select="choose"
            @sort="sortBy"
          />
          <div v-if="!home" class="pager">
            <span class="muted">共 {{ data.total }} 条</span>
            <el-pagination
              small
              v-model:current-page="current"
              v-model:page-size="size"
              :page-sizes="[10, 20, 50]"
              :pager-count="5"
              :layout="small ? 'prev,pager,next' : 'sizes,prev,pager,next'"
              :total="data.total"
            />
          </div>
        </section>
        <AccountDetail
          v-if="selected && accounts && !small"
          :account="selected"
          :admin="admin"
          @edit="edit = selected"
        />
        <el-drawer
          v-if="selected && accounts && small"
          v-model="drawer"
          size="min(400px, 94vw)"
          :with-header="false"
          title="账户详情"
          destroy-on-close
        >
          <el-button class="back" @click="drawer = false">返回列表</el-button>
          <AccountDetail :account="selected" :admin="admin" @edit="edit = selected" />
        </el-drawer>
      </div>
      <p class="source">
        人民币元　·　模拟基线 {{ timestamp(data.asOf) }}　·　余额最新记录
        {{ data.updatedAt ? timestamp(data.updatedAt) : '不可用' }}（北京）
      </p>
    </template>
  </div>
  <EditorDialog
    v-if="edit !== undefined"
    :allowed-groups="writableGroups"
    :account="edit"
    @close="edit = undefined"
    @saved="saved"
  />
</template>
<style scoped>
.visuals,
.with-detail {
  display: grid;
  gap: var(--gap);
  min-width: 0;
}
.visuals {
  grid-template-columns: minmax(0, 2.05fr) minmax(310px, 1fr);
}
.with-detail {
  grid-template-columns: minmax(0, 1fr) minmax(286px, 26%);
  align-items: start;
}
.filters .searchbox {
  width: 228px;
}
.searchbox :deep(.el-input-group__append) {
  padding: 0;
}
.searchbox button {
  display: grid;
  place-items: center;
  width: 38px;
  height: 32px;
}
.total {
  font-size: 13px;
}
.source {
  text-align: right;
  font-size: 12px;
  color: var(--muted);
}
.back {
  margin-bottom: 12px;
}
@media (max-width: 960px) {
  .visuals {
    grid-template-columns: minmax(0, 1fr);
  }
}
@media (max-width: 690px) {
  .filters .searchbox {
    width: 100%;
  }
  .filters .el-select {
    max-width: 39%;
  }
  .filters {
    gap: 7px;
  }
  .filters .grow {
    display: none;
  }
  .total {
    font-size: 12px;
  }
  .phead {
    padding-block: 10px;
  }
}
</style>
