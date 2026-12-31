<script setup lang="ts">
import BusinessRows from '../BusinessRows.vue'
import { computed, shallowRef, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import { RefreshCw, Plus, Search } from '@lucide/vue'
import { ElMessage } from 'element-plus'
import { useRead } from '../useRead'
import { useSession } from '../session'
import { managedGroups } from '../permissions'
import { accountTypes, levels, statuses, statusLabel, type Account, type Portfolio } from '../types'
import { normalizeGroups, type Directory, type DirectoryAction, type Profile } from './directory'
import ProfileDetails from './ProfileDetails.vue'
import EditorDialog from './EditorDialog.vue'
import DirectoryDialog from './DirectoryDialog.vue'

const session = useSession()
const router = useRouter(),
  route = useRoute()
const id = computed(() => (typeof route.query.account === 'string' ? route.query.account : ''))
const writable = computed(() => session.can('accounts.write'))
const section = shallowRef('内部账户')
const profileTab = shallowRef('基础资料')
const action = shallowRef<DirectoryAction>()
const edit = shallowRef<Account | null>()
const page = shallowRef(1)
const group = shallowRef('')
const level = shallowRef('')

const type = shallowRef('')
const status = shallowRef('')
const query = shallowRef('')
const applied = shallowRef('')
const directory = useRead<Directory>(shallowRef('/api/account-directory'))
const size = 20
const list = useRead<Portfolio>(
  computed(() =>
    section.value === '内部账户'
      ? '/api/accounts?' +
        new URLSearchParams({
          q: applied.value,
          group: group.value,
          level: level.value,

          type: type.value,
          status: status.value,
          page: String(page.value),
          size: String(size),
          days: '0',
        })
      : '',
  ),
)
const profile = useRead<Profile>(
  computed(() => (/^\d{6,18}$/.test(id.value) ? '/api/accounts/' + id.value + '/profile' : '')),
)
const groupNames = computed(() => normalizeGroups(directory.data.value))
const allowedGroups = computed(() => managedGroups(session.user, groupNames.value))
const canManage = computed(() => writable.value && directory.data.value?.canManage)
const canBatch = computed(() => !!allowedGroups.value.length && !!directory.data.value?.templates.length)
const metadata = computed(() => directory.data.value)
const accounts = computed(() => list.data.value)
const current = computed(() => profile.data.value)
const error = computed(() => directory.error.value || list.error.value)
const groups = computed(
  () =>
    metadata.value?.groups.filter((g) =>
      [g.name, g.kind, g.parent].some((s) => s.includes(applied.value)),
    ) ?? [],
)
const templates = computed(
  () =>
    metadata.value?.templates.filter((t) =>
      [t.name, t.type, t.level, t.purpose].some((s) => s.includes(applied.value)),
    ) ?? [],
)
const total = computed(() =>
  section.value === '内部账户'
    ? (accounts.value?.total ?? 0)
    : section.value === '账户组'
      ? groups.value.length
      : templates.value.length,
)
const loading = computed(() => !metadata.value || (section.value === '内部账户' && !accounts.value))
function slice<T>(rows: T[]) {
  return rows.slice((page.value - 1) * size, page.value * size)
}
watch([group, status, type, level, applied], () => (page.value = 1), { flush: 'sync' })
watch(section, reset, { flush: 'sync' })
function reset() {
  query.value = applied.value = group.value = level.value = type.value = status.value = ''
  page.value = 1
}
function createFirstGroup() {
  section.value = '账户组'
  action.value = { kind: 'group' }
}
function find() {
  applied.value = query.value.trim()
  page.value = 1
}
function reload() {
  list.refresh()
  directory.refresh()
  profile.refresh()
}
function show(account?: string) {
  void router.replace({ path: '/directory', query: account ? { account } : {} })
}
watch(id, () => {
  profileTab.value = '基础资料'
  action.value = undefined
  edit.value = undefined
})
watch(
  [current, metadata],
  ([row, groups]) => {
    if (
      row &&
      row.account.id === id.value &&
      groups &&
      writable.value &&
      route.query.edit === '1' &&
      row.account.status !== '已销户'
    ) {
      edit.value = row.account
      show(row.account.id)
    }
  },
  { immediate: true },
)
function close(blocked: boolean) {
  action.value = undefined
  if (blocked) reload()
}
function saved(message: string, firstID?: string) {
  action.value = undefined
  edit.value = undefined
  if (firstID) {
    section.value = '内部账户'
    reset()
    query.value = applied.value = firstID
    show(firstID)
  }
  reload()
  ElMessage.success(message)
}
function accountSaved(account: Account) {
  saved('账户已保存 · v' + account.version, edit.value ? undefined : account.id)
}
</script>

<template>
  <section class="panel directory">
    <nav aria-label="账户分类">
      <button
        v-for="tab in ['内部账户', '账户组', '开户模板']"
        :key="tab"
        type="button"
        :aria-pressed="tab === section"
        @click="section = tab"
      >
        {{ tab }}
      </button>
    </nav>
    <form class="toolbar filters" role="search" @submit.prevent="find">
      <el-input
        aria-label="搜索账户"
        v-model="query"
        :prefix-icon="Search"
        :placeholder="section === '内部账户' ? '名称或账户编号' : '搜索' + section"
        maxlength="40"
        clearable
        @clear="find"
      />
      <el-button native-type="submit">查询</el-button>
      <el-button :icon="RefreshCw" aria-label="刷新账户" @click="reload" />
      <button type="button" class="link" @click="reset">重置</button>
      <span class="grow" />
      <el-button
        v-if="section === '账户组' && canManage"
        type="primary"
        :icon="Plus"
        @click="action = { kind: 'group' }"
        >新增账户组</el-button
      >
      <el-button
        v-if="section === '开户模板' && canManage"
        type="primary"
        :icon="Plus"
        @click="action = { kind: 'template' }"
        >新增开户模板</el-button
      >
      <el-button v-if="section !== '账户组' && canBatch" @click="action = { kind: 'batch' }"
        >模板开户</el-button
      >
      <el-button
        v-if="section === '内部账户' && allowedGroups.length"
        type="primary"
        :icon="Plus"
        @click="edit = null"
        >新增账户</el-button
      >
      <el-button v-else-if="section === '内部账户' && canManage" type="primary" @click="createFirstGroup"
        >先新增账户组</el-button
      >
    </form>
    <div v-if="section === '内部账户'" class="toolbar selects">
      <el-select
        v-model="group"
        aria-label="账户分组"
        placeholder="全部账户组"
        filterable
        clearable
        value-on-clear=""
        ><el-option v-for="name in groupNames" :key="name" :value="name"
      /></el-select>
      <el-select
        v-model="level"
        aria-label="主子关系"
        placeholder="全部主子关系"
        clearable
        value-on-clear=""
        ><el-option v-for="v in levels" :label="v === '独立账户' ? '待归类' : v" :key="v" :value="v"
      /></el-select>
      <el-select v-model="type" aria-label="账户类型" placeholder="全部类型" clearable value-on-clear=""
        ><el-option v-for="v in accountTypes" :key="v" :value="v"
      /></el-select>
      <el-select
        v-model="status"
        aria-label="账户状态"
        placeholder="全部状态"
        clearable
        value-on-clear=""
        ><el-option v-for="v in statuses" :key="v" :value="v" :label="statusLabel(v)"
      /></el-select>
    </div>
    <p v-if="error" role="alert" class="loading">
      {{ error }} <button class="link" @click="reload">重试</button>
    </p>
    <template v-else>
      <div class="scroll">
        <table v-if="section === '内部账户'" aria-label="内部账户">
          <thead>
            <tr>
              <th>账户名称</th>
              <th>账户编号</th>
              <th>账户组</th>
              <th>主子关系</th>

              <th>类型</th>
              <th>上级主账户</th>
              <th>状态</th>
              <th>版本</th>
              <th>操作</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="a in accounts?.items" :key="a.id">
              <td>
                <button class="link" @click="show(a.id)">{{ a.name }}</button>
              </td>
              <td class="num">{{ a.id }}</td>
              <td>{{ a.group }}</td>
              <td>{{ a.level === '独立账户' ? '待归类' : a.level }}</td>

              <td>{{ a.type }}</td>
              <td>{{ a.parentHidden ? '无权查看' : a.parent || '—' }}</td>
              <td
                :class="{
                  positive: a.status === '正常',
                  negative: ['已冻结', '已销户', '已停用', '禁止交易'].includes(a.status),
                }"
              >
                {{ statusLabel(a.status) }}
              </td>
              <td class="muted">v{{ a.version }}</td>
              <td><button class="link" @click="show(a.id)">查看详情</button></td>
            </tr>
          </tbody>
        </table>
        <table v-else-if="section === '账户组'" aria-label="账户组">
          <thead>
            <tr>
              <th>组名</th>
              <th>组织类型</th>
              <th>上级组</th>
              <th>版本</th>
              <th v-if="canManage">操作</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="g in slice(groups)" :key="g.name">
              <td>{{ g.name }}</td>
              <td>{{ g.kind }}</td>
              <td>{{ g.parent || '—' }}</td>
              <td class="muted">v{{ g.version }}</td>
              <td v-if="canManage">
                <button class="link" @click="action = { kind: 'group', group: g }">编辑</button>
              </td>
            </tr>
          </tbody>
        </table>
        <table v-else aria-label="开户模板">
          <thead>
            <tr>
              <th>模板</th>
              <th>主子关系</th>

              <th>账户类型</th>
              <th>初始状态</th>
              <th>IF 保证金草稿</th>
              <th>版本</th>
              <th v-if="canBatch || canManage">操作</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="t in slice(templates)" :key="t.name">
              <td>{{ t.name }}</td>
              <td>{{ t.level === '独立账户' ? '待归类' : t.level }}</td>

              <td>{{ t.type }}</td>
              <td>{{ statusLabel(t.status) }}</td>
              <td>{{ t.marginRate }}%</td>
              <td class="muted">v{{ t.version }}</td>
              <td v-if="canBatch || canManage">
                <button
                  v-if="canManage"
                  class="link"
                  @click="action = { kind: 'template', template: t }"
                >
                  编辑
                </button>
                <button
                  v-if="canBatch && t.level !== '独立账户'"
                  class="link"
                  @click="action = { kind: 'batch', template: t }"
                >
                  开户
                </button>
              </td>
            </tr>
          </tbody>
        </table>
      </div>
      <p v-if="loading || !total" role="status" class="loading">
        {{ loading ? '正在查询…' : '暂无匹配的记录' }}
      </p>
      <div v-if="!loading" class="pager">
        <span>共 {{ total }} 条</span>
        <el-pagination
          v-if="total > size"
          v-model:current-page="page"
          size="small"
          :pager-count="5"
          layout="prev,pager,next"
          :total="total"
          :page-size="size"
        />
      </div>
      <p class="foot muted">
        {{
          section === '账户组'
            ? '组织层级仅用于归类，授权不会沿层级自动继承。'
            : section === '开户模板'
              ? '按开户时模板版本继承。IF 旧模拟草稿不参与费率试算。'
              : '点击账户名称管理资料和登录。柜台路由与主子关系可在「账户关联」中查看。'
        }}
      </p>
    </template>

    <p v-if="section === '内部账户' && session.admin" class="foot">
      <RouterLink class="link" to="/account-links">账户关联与路由</RouterLink> · 开户前请确认已维护
      <RouterLink class="link" to="/reference">人民币及币种精度</RouterLink>
    </p>
    <BusinessRows
      page="directory"
      v-if="section === '内部账户' && !group && !level && !type && !status"
      :search="applied"
    />
  </section>
  <el-drawer v-if="id" :model-value="true" title="内部账户" size="min(480px, 95vw)" @close="show()">
    <p v-if="!/^\d{6,18}$/.test(id)" role="alert">账户编号无效</p>
    <p v-else-if="profile.error.value" role="alert">
      {{ profile.error.value }} <button class="link" @click="profile.refresh">重试</button>
    </p>
    <ProfileDetails
      v-model:tab="profileTab"
      v-else-if="current && current.account.id === id"
      :key="current.account.id"
      :profile="current"
      :writable="writable && !!metadata"
      @edit="edit = current.account"
      @change="action = $event"
    />
    <p v-else class="loading">正在查询…</p>
  </el-drawer>
  <EditorDialog
    v-if="edit !== undefined && writable"
    :allowed-groups="allowedGroups"
    :account="edit"
    @saved="accountSaved"
    @close="edit = undefined"
  />
  <DirectoryDialog
    v-if="action && metadata && writable"
    :action="action"
    :directory="metadata"
    :allowed-groups="allowedGroups"
    @saved="saved"
    @close="close"
  />
</template>

<style scoped>
nav {
  display: flex;
  gap: 24px;
  padding: 0 var(--pad);
  border-bottom: 1px solid var(--line);
}
nav button {
  height: 46px;
  color: var(--text);
  border-bottom: 2px solid transparent;
}
nav button[aria-pressed='true'],
nav button:hover {
  color: var(--accent);
  border-color: var(--accent);
  font-weight: 600;
}
.filters {
  padding: 16px var(--pad);
}
.filters .el-input {
  width: min(240px, 100%);
}
.filters .el-button {
  margin: 0;
}
.selects {
  padding: 0 var(--pad) 14px;
}
.selects .el-select {
  width: 162px;
}
.scroll {
  overflow-x: auto;
}
table {
  font-size: 13px;
  white-space: nowrap;
  width: 100%;
  border-collapse: collapse;
  text-align: left;
}
td,
th {
  height: 37px;
  padding: 0 11px;
  border-bottom: 1px solid var(--line);
}
th {
  font-weight: 500;
  font-size: 12px;
  background: var(--soft);
  color: var(--text);
}
:is(td, th):first-child {
  padding-left: var(--pad);
}
:is(td, th):last-child {
  text-align: right;
  padding-right: var(--pad);
}
tbody tr:hover {
  background: var(--soft);
}
.link + .link {
  margin-left: 15px;
}
.foot {
  padding: 12px var(--pad);
  font-size: 13px;
  border-top: 1px solid var(--line);
}
@media (max-width: 620px) {
  .selects {
    display: grid;
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
  .selects .el-select {
    width: 100%;
  }
  .filters .el-input {
    flex: 1;
    min-width: 130px;
  }
  .filters .grow {
    display: none;
  }
}
</style>
