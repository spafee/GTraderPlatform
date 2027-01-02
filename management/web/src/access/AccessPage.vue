<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { Plus, RefreshCw, Search } from '@lucide/vue'
import { ElMessage } from 'element-plus'
import { useRead } from '../useRead'
import { timestamp } from '../format'
import CounterPasswordPanel from '../CounterPasswordPanel.vue'
import { useSession } from '../session'
import AccessDialog from './AccessDialog.vue'
import {
  categories,
  roleSummary,
  scopeSummary,
  parameterSummary,
  sessionSummary,
  type AccessSnapshot,
  type Edit,
} from './model'

const session = useSession()
const runtime = computed(() => session.user?.dataProfile === 'runtime')
const proofOnly = computed(() => runtime.value && !session.user?.businessDay)
const tabs = computed<Edit['kind'][]>(() =>
  proofOnly.value ? ['users', 'sessions'] : ['users', 'groups', 'roles', 'sessions'],
)
const { data, error, refresh } = useRead<AccessSnapshot>(shallowRef('/api/access'))
const current = shallowRef<Edit['kind']>('users')
const search = shallowRef('')
const page = shallowRef(1)
const edit = shallowRef<Edit>()
const hints = {
  users:
    '平台密码与柜台交易密码分开管理。可按登录名、部门或交易账户编号查找。管理员请在侧栏修改自己的密码。',
  groups: '同一用户组内共享角色。账户组与独立账户按并集授权。',
  roles: '按职责授予权限。调整角色将影响绑定该角色的所有用户组。',
  sessions: '按登录名汇总共享管理库的会话。强制下线会结束该用户在所有实例和设备上的会话。',
}
const pageSize = 20
const groupsByName = computed(() => new Map(data.value?.groups.map((g) => [g.name, g])))
const sessions = computed(() => sessionSummary(data.value?.sessions ?? []))
const guide = computed(() => {
  if (proofOnly.value || !data.value || current.value === 'sessions' || current.value === 'roles') return
  if (!data.value.roles.length) return 'roles'
  if (current.value === 'users' && !data.value.groups.length) return 'groups'
})
const results = computed(() => {
  const term = search.value.toLowerCase().trim()
  const matches = (...parts: string[]) => parts.some((part) => part.toLowerCase().includes(term))
  const groups = groupsByName.value
  return {
    users: (data.value?.users ?? []).filter((u) =>
      matches(
        u.username,
        u.department ?? '',
        u.accountId ?? '',
        u.accountRun ?? '',
        u.group ?? '',
        groups.get(u.group)?.role ?? '',
      ),
    ),
    groups: (data.value?.groups ?? []).filter((g) =>
      matches(g.name, g.role, scopeSummary(g), parameterSummary(g)),
    ),
    roles: (data.value?.roles ?? []).filter((r) => matches(r.name, roleSummary(r.permissions))),
    sessions: sessions.value.filter((s) => matches(s.username)),
  }
})
const total = computed(() => results.value[current.value].length)
function slice<T>(rows: T[]) {
  return rows.slice((page.value - 1) * pageSize, page.value * pageSize)
}
watch(current, () => {
  search.value = ''
  page.value = 1
})
watch(search, () => {
  page.value = 1
})
watch(total, (n) => {
  if (n && page.value > Math.ceil(n / pageSize)) page.value = Math.ceil(n / pageSize)
})

function newEntry() {
  switch (current.value) {
    case 'users':
      edit.value = { kind: 'users' }
      break
    case 'groups':
      edit.value = { kind: 'groups' }
      break
    case 'roles':
      edit.value = { kind: 'roles' }
      break
  }
}
function saved(name: string, created: boolean) {
  const notice = current.value === 'sessions' ? '已强制下线' : '已保存'
  edit.value = undefined
  if (created) search.value = name
  ElMessage.success(name + ' ' + notice)
  refresh()
}
function close(blocked: boolean) {
  edit.value = undefined
  if (blocked) refresh()
}
</script>
<template>
  <section class="panel access">
    <nav aria-label="权限分类" class="tabs">
      <button
        v-for="key in tabs"
        :key="key"
        type="button"
        :aria-pressed="current === key"
        @click="current = key"
      >
        {{ categories[key] }}
      </button>
    </nav>
    <div class="toolbar filters">
      <el-input
        v-model="search"
        aria-label="筛选权限资料"
        :prefix-icon="Search"
        :placeholder="'筛选' + categories[current] + '…'"
        clearable
        maxlength="80"
      />
      <el-button aria-label="刷新权限资料" :icon="RefreshCw" @click="refresh" />
      <span class="grow"></span>
      <el-button
        v-if="current === 'users'"
        :disabled="!data"
        @click="edit = { kind: 'users', action: 'account-login' }"
        >新增交易账户登录名</el-button
      >
      <el-button v-if="guide" @click="current = guide" type="primary"
        >先创建{{ categories[guide] }}</el-button
      >
      <el-button
        v-else-if="!proofOnly && current !== 'sessions'"
        :disabled="!data"
        type="primary"
        :icon="Plus"
        @click="newEntry"
        >新增{{ categories[current] }}</el-button
      >
    </div>
    <p v-if="error" role="alert" class="loading">
      {{ error }} <button class="link" @click="refresh">重试</button>
    </p>
    <p v-else-if="!data" role="status" class="loading">正在查询…</p>
    <template v-else>
      <div class="scroll">
        <table v-if="current === 'users'" aria-label="管理用户">
          <thead>
            <tr>
              <th>登录名</th>
              <th>部门</th>
              <th>用户组</th>
              <th>角色</th>
              <th>交易账户范围</th>
              <th>状态</th>
              <th>版本</th>
              <th>操作</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="u in slice(results.users)" :key="u.username">
              <td class="identifier">{{ u.username }}</td>
              <td>
                <button
                  v-if="!proofOnly && !u.builtin && !u.accountId && u.departmentVersion !== undefined"
                  class="link"
                  :aria-label="'调整部门 ' + u.username"
                  @click="edit = { kind: 'users', user: u, action: 'department' }"
                >
                  {{ u.department || '设置部门' }}
                </button>
                <span v-else>{{ u.department || '—' }}</span>
              </td>
              <td>{{ u.builtin ? '系统内置' : u.accountId ? '单一账户' : u.group }}</td>
              <td>
                {{
                  u.builtin
                    ? u.username === 'admin'
                      ? '管理员'
                      : '只读用户'
                    : u.accountId
                      ? '账户只读'
                      : (groupsByName.get(u.group)?.role ?? '不可用')
                }}
              </td>
              <td class="scope">
                {{ u.builtin ? '全部交易账户' : u.accountId || scopeSummary(groupsByName.get(u.group)) }}
                <small v-if="u.accountRun" class="muted"> · 运行批次 {{ u.accountRun }}</small>
              </td>
              <td>
                <span v-if="!u.enabled" class="negative">已禁用</span>
                <span v-if="u.locked" class="negative"> 已锁定</span>
                <span v-else-if="u.lockedUntil" class="negative">
                  临时锁定至 {{ timestamp(u.lockedUntil) }}（北京）</span
                >
                <span
                  v-else-if="
                    runtime && u.accountId && (!u.accountRun || u.accountRun !== data.currentRun)
                  "
                  class="negative"
                  >非当前批次，无法登录</span
                >
                <span v-else-if="u.enabled" class="positive">正常</span>
                <small v-if="u.mustChangePassword" class="muted"> · 待改密</small>
                <small v-if="u.failedAttempts" class="muted"> · 失败 {{ u.failedAttempts }} 次</small>
              </td>
              <td class="muted">v{{ u.version }}</td>
              <td>
                <span v-if="u.username === 'admin'" class="muted">受保护</span>
                <template v-else>
                  <button
                    class="link"
                    @click="edit = { kind: 'users', user: u, action: 'reset-password' }"
                  >
                    重置密码
                  </button>
                  <button
                    v-if="u.locked || u.lockedUntil"
                    class="link"
                    @click="edit = { kind: 'users', user: u, action: 'unlock' }"
                  >
                    解锁
                  </button>
                  <button
                    v-else
                    class="link negative"
                    @click="edit = { kind: 'users', user: u, action: 'lock' }"
                  >
                    锁定
                  </button>
                </template>
                <template v-if="!proofOnly && !u.builtin && !u.accountId">
                  <button class="link" @click="edit = { kind: 'users', user: u }">编辑</button>
                  <button
                    class="link"
                    :class="{ negative: u.enabled }"
                    @click="edit = { kind: 'users', user: u, action: 'toggle' }"
                  >
                    {{ u.enabled ? '禁用' : '启用' }}
                  </button>
                </template>
              </td>
            </tr>
          </tbody>
        </table>
        <table v-else-if="current === 'groups'" aria-label="用户组">
          <thead>
            <tr>
              <th>用户组</th>
              <th>角色</th>
              <th>交易账户范围</th>
              <th>市场参数范围</th>
              <th>成员数</th>
              <th>版本</th>
              <th>操作</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="g in slice(results.groups)" :key="g.name">
              <td class="identifier">{{ g.name }}</td>
              <td>{{ g.role }}</td>
              <td class="scope">{{ scopeSummary(g) }}</td>
              <td class="scope">{{ parameterSummary(g) }}</td>
              <td>{{ data.users.filter((u) => u.group === g.name).length }}</td>
              <td class="muted">v{{ g.version }}</td>
              <td><button class="link" @click="edit = { kind: 'groups', group: g }">编辑</button></td>
            </tr>
          </tbody>
        </table>
        <table v-else-if="current === 'roles'" aria-label="角色">
          <thead>
            <tr>
              <th>角色</th>
              <th>功能权限</th>
              <th>关联用户组</th>
              <th>版本</th>
              <th>操作</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="r in slice(results.roles)" :key="r.name">
              <td class="identifier">{{ r.name }}</td>
              <td class="scope">{{ roleSummary(r.permissions) }}</td>
              <td class="scope">
                {{
                  data.groups
                    .filter((g) => g.role === r.name)
                    .map((g) => g.name)
                    .join('、') || '未分配'
                }}
              </td>
              <td class="muted">v{{ r.version }}</td>
              <td><button class="link" @click="edit = { kind: 'roles', role: r }">编辑</button></td>
            </tr>
          </tbody>
        </table>
        <table v-else aria-label="在线会话">
          <thead>
            <tr>
              <th>登录名</th>
              <th>在线会话数</th>
              <th>最近登录（北京）</th>
              <th>最早到期（北京）</th>
              <th>操作</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="s in slice(results.sessions)" :key="s.username">
              <td class="identifier">{{ s.username }}</td>
              <td>{{ s.count }}</td>
              <td>{{ timestamp(s.startedAt) }}</td>
              <td>{{ timestamp(s.expiresAt) }}</td>
              <td>
                <span v-if="s.current || s.username === 'admin'" class="muted">{{
                  s.current ? '当前登录' : '受保护'
                }}</span>
                <button
                  v-else
                  class="link negative"
                  @click="edit = { kind: 'sessions', username: s.username }"
                >
                  强制下线
                </button>
              </td>
            </tr>
          </tbody>
        </table>
      </div>
      <p v-if="!total" class="loading">{{ search ? '没有匹配的记录' : '暂无' + categories[current] }}</p>
      <div class="pager">
        <span>共 {{ total }} {{ current === 'sessions' ? '位在线用户' : '条' }}</span>
        <el-pagination
          v-if="total > pageSize"
          size="small"
          :pager-count="5"
          layout="prev,pager,next"
          v-model:current-page="page"
          :total="total"
          :page-size="pageSize"
        />
      </div>
      <p class="hint muted">
        <template v-if="runtime && current === 'users'"
          >当前运行批次 · {{ data.currentRun || '不可用' }}。账户登录名仅在绑定的批次有效。</template
        >{{ hints[current] }}
      </p>
    </template>
  </section>
  <CounterPasswordPanel v-if="current === 'users'" />
  <AccessDialog
    :runtime="runtime"
    v-if="edit && data"
    :edit="edit"
    :snapshot="data"
    @saved="saved"
    @close="close"
  />
</template>
<style scoped>
.tabs {
  display: flex;
  gap: 24px;
  padding: 0 var(--pad);
  border-bottom: 1px solid var(--line);
}
.tabs button {
  height: 48px;
  color: var(--text);
  border-bottom: 2px solid transparent;
  white-space: nowrap;
}
.tabs button[aria-pressed='true'],
.tabs button:hover {
  color: var(--accent);
  border-color: var(--accent);
  font-weight: 600;
}
.filters {
  padding: 16px var(--pad);
}
.filters .el-input {
  width: 220px;
}
.access table {
  border-collapse: collapse;
  width: 100%;
  font-size: 13px;
  white-space: nowrap;
  text-align: left;
}
.access td,
.access th {
  height: 37px;
  padding: 0 12px;
  border-bottom: 1px solid var(--line);
}
.access th {
  background: var(--soft);
  font-size: 12px;
  font-weight: 500;
  color: var(--text);
}
.access tbody tr:hover {
  background: var(--soft);
}
.access :is(td, th):first-child {
  padding-left: var(--pad);
}
.access :is(td, th):last-child {
  padding-right: var(--pad);
  text-align: right;
}
.identifier {
  font-weight: 600;
}
.scope {
  white-space: normal;
  min-width: 175px;
  max-width: 460px;
  line-height: 1.65;
  overflow-wrap: anywhere;
}
.link + .link {
  margin-left: 16px;
}
.hint {
  font-size: 13px;
  border-top: 1px solid var(--line);
  padding: 12px var(--pad);
}
@media (max-width: 580px) {
  .tabs {
    justify-content: space-between;
    gap: 10px;
  }
  .filters .el-input {
    flex: 1;
    min-width: 115px;
  }
  .filters .grow {
    display: none;
  }
}
</style>
