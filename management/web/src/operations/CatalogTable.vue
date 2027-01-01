<script setup lang="ts">
import { computed, reactive, shallowRef } from 'vue'
import { Plus, RefreshCw, Search } from '@lucide/vue'
import { ElMessage } from 'element-plus'
import {
  bases,
  catalogs,
  identity,
  isAmount,
  showField,
  type Kind,
  type Page,
  type RecordRow,
  type Fields,
} from './schema'
import MarketRulePanel from './MarketRulePanel.vue'
const riskPanel = shallowRef<InstanceType<typeof MarketRulePanel>>()
const lotPanel = shallowRef<InstanceType<typeof MarketRulePanel>>()
import PriceReviewPanel from './PriceReviewPanel.vue'
import RecordEditor from './RecordEditor.vue'
import CatalogTransfer from './CatalogTransfer.vue'
import CatalogRestore from './CatalogRestore.vue'
import { useSession } from '../session'
import { useRead } from '../useRead'
import { isDate } from './validation'

const session = useSession()
const props = defineProps<{ kind: Kind; admin: boolean; exportable?: boolean; priceFocus?: string }>()
const emit = defineEmits<{ changed: [] }>()
const revision = shallowRef(0)
const states = { pending: '待复核', approved: '已通过', rejected: '已驳回', legacy: '原有价格' }
const catalog = computed(() => catalogs[props.kind])
const query = shallowRef('')
const search = shallowRef('')
const fx = reactive({ base: '', quote: '', basis: '', day: '' })
const appliedFilters = shallowRef<Fields>({})
const page = shallowRef(1)
const selection = shallowRef<RecordRow>()
const url = computed(
  () =>
    '/api/ops/' +
    props.kind +
    '?' +
    new URLSearchParams({ q: search.value, page: String(page.value), ...appliedFilters.value }),
)
const { data, error, refresh } = useRead<Page>(url)

function draftFilters() {
  return Object.fromEntries(Object.entries(fx).filter(([, value]) => value))
}
const dirty = computed(
  () =>
    query.value.trim() !== search.value ||
    JSON.stringify(draftFilters()) !== JSON.stringify(appliedFilters.value),
)

function applySearch() {
  fx.base = fx.base.toUpperCase().trim()
  fx.quote = fx.quote.toUpperCase().trim()
  if ([fx.base, fx.quote].some((code) => code && !/^[A-Z]{3}$/.test(code))) {
    ElMessage.warning('币种代码应为三个字母')
    return
  }
  if (fx.day && !isDate(fx.day)) {
    ElMessage.warning('请输入有效报价日')
    return
  }
  appliedFilters.value = draftFilters()
  search.value = query.value.trim()
  page.value = 1
  refresh()
}
function reset() {
  query.value = ''
  Object.assign(fx, { base: '', quote: '', basis: '', day: '' })
  applySearch()
}
function newRecord() {
  selection.value = {
    fields: Object.fromEntries(catalog.value.fields.map((f) => [f.id, f.defaultValue ?? ''])),
    version: 0,
  }
}
function reload() {
  revision.value++
  refresh()
  emit('changed')
}
function close(blocked: boolean) {
  selection.value = undefined
  if (blocked) reload()
}
function saved(row: RecordRow) {
  selection.value = undefined
  ElMessage.success(
    props.kind === 'price' ? '价格已提交复核' : catalog.value.title + '已保存 · 版本 ' + row.version,
  )
  if (row.version === 1) {
    revision.value++
    if (props.kind === 'fx') {
      query.value = ''
      for (const key of Object.keys(fx) as (keyof typeof fx)[]) fx[key] = row.fields[key]
    } else query.value = row.fields[catalog.value.keys[0]]
    applySearch()
    emit('changed')
  } else reload()
}
</script>

<template>
  <p v-if="kind === 'parameter' && session.user?.parameterMarkets?.length" class="muted">
    市场参数范围 · {{ session.user.parameterMarkets.join('、') }}
  </p>
  <MarketRulePanel v-if="kind === 'parameter'" ref="lotPanel" setting="maxLots" />
  <MarketRulePanel v-if="kind === 'parameter'" ref="riskPanel" setting="riskAlert" />
  <PriceReviewPanel
    v-if="kind === 'price'"
    :revision="revision"
    :focus="priceFocus || ''"
    @changed="refresh"
  />
  <form role="search" @submit.prevent="applySearch">
    <div class="toolbar actions">
      <el-input
        v-model="query"
        aria-label="查询资料"
        clearable
        maxlength="80"
        :prefix-icon="Search"
        placeholder="输入代码、名称或日期"
        @clear="applySearch"
      />
      <el-button native-type="submit">查询</el-button>
      <el-button :icon="RefreshCw" @click="reload" aria-label="刷新资料" />
      <span class="grow" />
      <CatalogTransfer
        v-if="kind !== 'parameter' && (admin || exportable)"
        :kind="kind"
        :query="search"
        :writable="admin"
        :exportable="!!exportable"
        :filters="appliedFilters"
        @saved="reload"
      />
      <el-button v-if="admin" type="primary" :icon="Plus" @click="newRecord" :disabled="!data">
        新增{{ catalog.title }}
      </el-button>
      <span v-else class="muted">只读</span>
    </div>
    <div v-if="kind === 'fx'" class="toolbar precise">
      <label for="fx-base"
        >基准币<el-input id="fx-base" v-model="fx.base" clearable maxlength="3" placeholder="全部"
      /></label>
      <label for="fx-quote"
        >报价币<el-input id="fx-quote" v-model="fx.quote" clearable maxlength="3" placeholder="全部"
      /></label>
      <label for="fx-day">报价日<el-input id="fx-day" v-model="fx.day" type="date" /></label>
      <label for="fx-basis"
        >口径<el-select id="fx-basis" v-model="fx.basis" clearable placeholder="全部"
          ><el-option
            v-for="(label, code) in bases"
            :key="code"
            :label="label"
            :value="code" /></el-select
      ></label>
      <el-button link type="primary" @click="reset">重置</el-button>
    </div>
    <p v-if="dirty" role="status" class="pending warn">
      筛选条件已修改，请点击查询后查看结果{{ exportable ? '或导出' : '' }}。
    </p>
  </form>
  <div class="scroll">
    <table :aria-label="catalog.title">
      <thead>
        <tr>
          <th v-for="f in catalog.fields" :key="f.id" :class="{ numeric: isAmount(f) }">
            {{ f.label }}
          </th>
          <template v-if="kind === 'price'"
            ><th>录入状态</th>
            <th class="numeric">生效结算价</th></template
          >
          <th class="numeric">版本</th>
          <th v-if="admin" class="numeric">操作</th>
        </tr>
      </thead>
      <tbody>
        <tr v-for="row in data?.items" :key="identity(kind, row)">
          <td
            v-for="f in catalog.fields"
            :key="f.id"
            :class="{ 'num numeric': isAmount(f), code: f.id === catalog.keys[0] }"
          >
            <span v-if="f.id === 'state'" class="state" :class="{ open: row.fields.state === 'open' }">{{
              showField(f, row.fields)
            }}</span>
            <template v-else>{{ showField(f, row.fields) }}</template>
          </td>
          <template v-if="kind === 'price'"
            ><td>{{ row.state ? states[row.state] : '—' }}</td>
            <td class="numeric num">{{ row.published ?? '缺价' }}</td></template
          >
          <td class="numeric num muted">v{{ row.version }}</td>
          <td v-if="admin" class="numeric">
            <el-button
              link
              type="primary"
              v-if="kind === 'parameter' && row.fields.setting === 'maxLots' && lotPanel?.canApply"
              @click="lotPanel?.submit(row)"
              >申请发布</el-button
            >
            <el-button
              v-if="kind === 'parameter' && row.fields.setting === 'riskAlert' && riskPanel?.canApply"
              link
              type="primary"
              @click="riskPanel?.submit(row)"
              >申请发布</el-button
            >
            <CatalogRestore
              v-if="kind !== 'parameter' && row.version > 1"
              :kind="kind"
              :record="row"
              @saved="reload"
            />
            <el-button link type="primary" @click="selection = row">编辑</el-button>
          </td>
        </tr>
      </tbody>
    </table>
  </div>
  <div v-if="error" class="empty" role="alert">
    {{ error }} <el-button link type="primary" @click="refresh">重试</el-button>
  </div>
  <div v-else-if="!data || !data.total" class="empty" role="status">
    {{
      data ? (kind === 'fx' ? '没有匹配的汇率，当前条件下汇率不可用' : '没有匹配的记录') : '正在读取…'
    }}
  </div>
  <div v-if="data" class="bottom">
    <span class="muted"
      >{{ search || Object.keys(appliedFilters).length ? '匹配' : '共' }} {{ data.total }} 条</span
    >
    <el-pagination
      v-if="data.total > data.pageSize"
      v-model:current-page="page"
      size="small"
      :total="data.total"
      :page-size="data.pageSize"
      :pager-count="5"
      layout="prev,pager,next"
    />
  </div>
  <p class="muted hint">{{ catalog.hint }}</p>
  <RecordEditor
    :parameter-markets="session.user?.parameterMarkets"
    v-if="selection && admin"
    :kind="kind"
    :record="selection"
    @close="close"
    @saved="saved"
  />
</template>

<style scoped>
@import './table.css';
.actions {
  padding: 16px var(--pad);
}
.actions .el-input {
  width: min(250px, 100%);
}
.actions .el-button {
  margin: 0;
}
.precise,
.pending {
  padding: 0 var(--pad) 12px;
  font-size: 13px;
}
.precise label {
  display: inline-flex;
  align-items: center;
  gap: 7px;
  white-space: nowrap;
}
.precise .el-input {
  width: 95px;
}
.precise label[for='fx-day'] .el-input {
  width: 150px;
}
.precise .el-select {
  width: 128px;
}
.grow {
  flex: 1;
}
.hint {
  border-top: 1px solid var(--line);
  padding: 12px var(--pad);
  font-size: 13px;
  margin: 0;
}
.bottom {
  display: flex;
  justify-content: space-between;
  align-items: center;
  flex-wrap: wrap;
  gap: 6px;
  padding: 10px var(--pad);
  font-size: 13px;
}
@media (max-width: 650px) {
  .actions .el-input {
    width: 100%;
  }
}
</style>
