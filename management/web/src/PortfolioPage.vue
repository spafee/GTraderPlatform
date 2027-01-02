<script setup lang="ts">
import { shallowRef, computed, watch, onUnmounted, defineAsyncComponent } from 'vue'
import { useRouter } from 'vue-router'
import { Download, Plus, CalendarDays, RefreshCw, Search, ShieldAlert, ChartColumn } from '@lucide/vue'
import { ElMessage } from 'element-plus'
import { useSession } from './session'
import { managedGroups } from './permissions'
import { statuses, statusLabel, type Account, type PortfolioRow, type PortfolioView } from './types'
import { useRead } from './useRead'
import { normalizeGroups, type Directory } from './accounts/directory'
import { money, timestamp } from './format'
import { usePortfolio } from './accounts/usePortfolio'
import AccountTree from './accounts/AccountTree.vue'
import ViewDialog from './accounts/ViewDialog.vue'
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
  runtime,
  columns,
  settings,
  preferences,
  reloadAfterConflict,
  viewPath,
  useSaved,
  savedView,
  canReadRun,
  changeSource,
  source,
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
const tree = shallowRef(false)
watch(viewPath, () => (tree.value = false))
async function locateAccount(id: string) {
  tree.value = false
  lookup.value = ''
  await router.push({ name: 'accounts', query: { id, portfolio: source.value } })
  if (small.value) drawer.value = true
}
const configuring = shallowRef(false)
watch(viewPath, () => (configuring.value = false))
function restoreView() {
  lookup.value = preferences.data.value?.settings?.q ?? ''
  drawer.value = false
  useSaved()
}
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
function choose(row: PortfolioRow) {
  open(row)
  if (accounts && small.value) drawer.value = true
}
function saved(row: Account) {
  const isNew = !edit.value
  edit.value = undefined
  selectedID.value = row.id
  if (isNew) {
    directory.refresh()
    router
      .replace({
        name: 'accounts',
        query: { id: row.id, portfolio: canReadRun.value ? 'management' : undefined },
      })
      .then((failure) => {
        if (failure) refresh()
      })
  } else refresh()
  ElMessage.success('离线配置已保存，版本 V' + row.version)
}
function goGroup(g: string) {
  router.push({ name: 'stats', query: { group: g, portfolio: source.value } })
}
const title = computed(() =>
  home
    ? '账户概览'
    : stats
      ? '账户资金明细'
      : accounts
        ? '账户列表'
        : runtime.value
          ? '保证金占比'
          : '账户风险度',
)
</script>
<template>
  <Teleport to="#page-tools" defer>
    <RouterLink class="btn optional" to="/calendar" v-if="home && data && session.can('reference.read')"
      ><CalendarDays :size="15" />{{ data.tradingDay }}</RouterLink
    >
    <RouterLink v-if="home" class="btn primary" :to="{ name: 'stats', query: { portfolio: source } }"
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
        v-if="stats && session.can('funds.read') && (!runtime || session.admin)"
        :to="
          runtime
            ? '/ledger?source=run'
            : { name: 'ledger', query: { group: group || undefined, currency: 'CNY' } }
        "
        >{{ runtime ? '查看逐单费用与占用' : '查看资金流水' }}</RouterLink
      >
      <el-button
        v-if="session.can('accounts.export')"
        :disabled="!data?.total"
        :loading="exporting"
        @click="download"
        ><Download :size="15" />导出明细</el-button
      >
      <el-button
        v-if="accounts && admin"
        :disabled="!writableGroups.length"
        :title="!writableGroups.length ? '请先在内部交易账户中创建账户组' : undefined"
        type="primary"
        @click="edit = null"
        ><Plus :size="16" />{{ runtime ? '新增内部账户' : '新增账户' }}</el-button
      >
    </template>
  </Teleport>
  <div class="stack">
    <div v-if="canReadRun" class="toolbar filters">
      <RouterLink v-if="accounts && admin && !writableGroups.length" class="link" to="/directory"
        >开户前请先配置币种和账户组</RouterLink
      >
      <el-select :model-value="source" aria-label="查看数据" style="width: 155px" @change="changeSource">
        <el-option value="run" label="已核账交易明细" />
        <el-option value="management" label="内部账户资金" />
      </el-select>
      <span v-if="runtime" class="muted">各户最新交易段 · 金额为原始最小单位 · 只读</span>
      <span v-else class="muted">内部账户资金 · 人民币元</span>
    </div>
    <div v-if="!home" class="toolbar filters">
      <form v-if="!stats || runtime" @submit.prevent="search" role="search" class="searchbox">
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
        v-if="!runtime"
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
        v-if="accounts && !runtime"
        v-model="status"
        placeholder="全部账户状态"
        aria-label="交易权限"
        clearable
        :value-on-clear="''"
        style="width: 142px"
      >
        <el-option v-for="s in statuses" :key="s" :value="s" :label="statusLabel(s)" />
      </el-select>
      <el-checkbox v-if="page === 'risk'" v-model="alertOnly"
        >仅预警账户 · {{ runtime ? '保证金占比' : '风险度' }} ≥ 65%</el-checkbox
      >
      <button class="link" @click="clear">重置</button>
      <span class="grow"></span>
      <button v-if="accounts && !runtime" class="link" @click="tree = true">主子账户树</button>
      <button
        v-if="preferences.error.value"
        class="link"
        :title="preferences.error.value"
        @click="preferences.refresh"
      >
        重试表格设置
      </button>
      <button v-else class="link" :disabled="!preferences.data.value" @click="configuring = true">
        表格设置
      </button>
      <button class="icon" title="刷新数据" aria-label="刷新数据" @click="refresh">
        <RefreshCw :size="16" />
      </button>
    </div>
    <AccountTree
      v-if="tree && accounts && !runtime"
      include-closed
      @close="tree = false"
      @pick="locateAccount"
    />
    <ViewDialog
      v-if="configuring && preferences.data.value"
      :key="viewPath"
      :path="viewPath"
      :page="page"
      :runtime="runtime"
      :current="settings"
      :saved="preferences.data.value"
      @applied="savedView"
      @restore="restoreView"
      @retry="reloadAfterConflict"
      @close="configuring = false"
    />
    <p v-if="directory.error.value" role="alert" class="negative">
      账户组读取失败 <button class="link" @click="directory.refresh">重试</button>
    </p>
    <div v-if="error" class="panel loading" role="alert">
      {{ error }} <button class="link" @click="refresh">重试</button>
    </div>
    <p v-else-if="!data" class="loading" role="status">正在读取账户数据…</p>
    <template v-else>
      <template v-if="chartPage && data.total">
        <p v-if="data.mixedCuts" class="muted">账户最新段的截止不同，未合计余额。</p>
        <MetricsStrip v-else :runtime="runtime" :summary="data.summary" :trend="data.trend" />
        <OperationsSummary v-if="home" />
        <div class="visuals">
          <TrendPanel
            :runtime="runtime"
            v-model:profit="profit"
            :trend="data.trend"
            :days="days"
            :stats="stats"
            @range="days = $event"
          />
          <DistributionPanel
            v-if="!data.mixedCuts"
            :runtime="runtime"
            :groups="data.groups"
            :stats="stats"
            :items="runtime || (stats && group) ? data.items : undefined"
            @select="goGroup"
            @account="(id) => router.push({ name: 'accounts', query: { id, portfolio: source } })"
          />
        </div>
      </template>
      <div :class="accounts && selected && !small ? 'with-detail' : ''">
        <section class="panel">
          <div class="phead">
            <h2>
              {{ title }} <small>{{ data.total }} 户 · {{ runtime ? '原始最小单位' : 'CNY' }}</small>
            </h2>
            <div class="toolbar">
              <RouterLink
                class="link warn"
                v-if="data.alertCount && home"
                :to="{ name: 'risk', query: { portfolio: source, alert: 'true' } }"
                ><ShieldAlert :size="15" />{{ data.alertCount }} 户预警</RouterLink
              >
              <RouterLink
                v-if="home"
                class="link optional"
                :to="{ name: 'accounts', query: { portfolio: source } }"
                >全部账户</RouterLink
              >
              <span v-else-if="data.total && !data.mixedCuts" class="muted num total"
                >{{ runtime ? '筛选余额' : '筛选权益' }}　{{ money(data.summary.equity) }}</span
              >
            </div>
          </div>
          <AccountTable
            :key="columns.join(',')"
            :layout="columns"
            :runtime="runtime"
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
          @edit="edit = $event"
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
          <AccountDetail :account="selected" :admin="admin" @edit="edit = $event" />
        </el-drawer>
      </div>
      <p v-if="data.run" class="source">
        运行 {{ data.run }} · 独立核账 {{ timestamp(data.asOf) }}（北京） · 余额变动为本段余额减期初 ·
        65% 为管理展示预警线
      </p>
      <p v-else class="source">
        人民币元　·　{{ session.user?.dataProfile === 'runtime' ? '管理账簿' : '模拟基线' }}
        {{ timestamp(data.asOf) }}　·　余额最新记录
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
