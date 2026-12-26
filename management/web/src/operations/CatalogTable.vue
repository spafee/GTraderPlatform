<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { Plus, RefreshCw, Search } from '@lucide/vue'
import { ElMessage } from 'element-plus'
import { catalogs, identity, isAmount, showField, type Kind, type Page, type RecordRow } from './schema'
import RecordEditor from './RecordEditor.vue'
import { useRead } from '../useRead'

const props = defineProps<{ kind: Kind; admin: boolean }>()
const catalog = computed(() => catalogs[props.kind])
const query = shallowRef('')
const search = shallowRef('')
const page = shallowRef(1)
const selection = shallowRef<RecordRow>()
const url = computed(
  () =>
    '/api/ops/' + props.kind + '?' + new URLSearchParams({ q: search.value, page: String(page.value) }),
)
const { data, error, refresh } = useRead<Page>(url)

function applySearch() {
  search.value = query.value.trim()
  page.value = 1
  refresh()
}
function newRecord() {
  selection.value = {
    fields: Object.fromEntries(catalog.value.fields.map((f) => [f.id, ''])),
    version: 0,
  }
}
function saved(row: RecordRow) {
  selection.value = undefined
  ElMessage.success(catalog.value.title + '已保存 · 版本 ' + row.version)
  if (row.version === 1) {
    query.value = row.fields.code || row.fields.market || row.fields.base
    applySearch()
  } else refresh()
}
</script>

<template>
  <form class="toolbar actions" role="search" @submit.prevent="applySearch">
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
    <el-button :icon="RefreshCw" @click="refresh" aria-label="刷新资料" />
    <span class="grow" />
    <el-button v-if="admin" type="primary" :icon="Plus" @click="newRecord" :disabled="!data">
      新增{{ catalog.title }}
    </el-button>
    <span v-else class="muted">只读</span>
  </form>
  <div class="scroll">
    <table :aria-label="catalog.title">
      <thead>
        <tr>
          <th v-for="f in catalog.fields" :key="f.id" :class="{ numeric: isAmount(f) }">
            {{ f.label }}
          </th>
          <th class="numeric">版本</th>
          <th v-if="admin" class="numeric">操作</th>
        </tr>
      </thead>
      <tbody>
        <tr v-for="row in data?.items" :key="identity(kind, row)">
          <td
            v-for="f in catalog.fields"
            :key="f.id"
            :class="{ 'num numeric': isAmount(f), code: f.id === 'code' }"
          >
            <span v-if="f.id === 'state'" class="state" :class="{ open: row.fields.state === 'open' }">{{
              showField(f, row.fields)
            }}</span>
            <template v-else>{{ showField(f, row.fields) }}</template>
          </td>
          <td class="numeric num muted">v{{ row.version }}</td>
          <td v-if="admin" class="numeric">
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
    {{ data ? '没有匹配的记录' : '正在读取…' }}
  </div>
  <div v-if="data" class="bottom">
    <span class="muted">{{ search ? '匹配' : '共' }} {{ data.total }} 条</span>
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
    v-if="selection && admin"
    :kind="kind"
    :record="selection"
    @close="selection = undefined"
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
