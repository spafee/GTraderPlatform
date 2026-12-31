<script setup lang="ts">
import { computed } from 'vue'
import { useSession } from '../session'
import { statusLabel } from '../types'
import { timestamp } from '../format'
import { draftNote, rates, type Profile, type DirectoryAction } from './directory'
const props = defineProps<{ profile: Profile; writable: boolean }>()
const emit = defineEmits<{ edit: []; change: [action: DirectoryAction] }>()
const session = useSession()
const account = props.profile.account
const bindings = props.profile.bindings
const tab = defineModel<string>('tab', { required: true })
const mutable = computed(() => props.writable && account.status !== '已销户')
</script>
<template>
  <div class="profile-sheet">
    <div class="toolbar top">
      <div class="grow">
        <h2>{{ account.name }}</h2>
        <p class="muted">{{ account.id }} · {{ account.group }} · v{{ account.version }}</p>
      </div>
      <el-button v-if="mutable" type="primary" @click="emit('edit')">编辑账户</el-button>
    </div>
    <div class="toolbar">
      <RouterLink
        v-if="session.admin"
        class="link"
        :to="{ path: '/account-links', query: { account: account.id } }"
        >账户关联与路由</RouterLink
      >
      <RouterLink
        v-if="session.can('trades.read')"
        class="link"
        :to="{
          path: '/trading',
          query: {
            account: account.id,
            source: session.user?.dataProfile === 'runtime' ? 'platform' : 'simulation',
          },
        }"
        >委托、成交与持仓</RouterLink
      >
      <RouterLink
        v-if="session.can('funds.read')"
        class="link"
        :to="{ path: '/reconcile', query: { account: account.id } }"
        >资金对账</RouterLink
      >
    </div>
    <nav aria-label="账户资料分类">
      <button
        v-for="label in ['基础资料', '交易员与旧关联', '登录与终端']"
        :key="label"
        type="button"
        :aria-pressed="label === tab"
        @click="tab = label"
      >
        {{ label }}
      </button>
    </nav>
    <template v-if="tab === '基础资料'">
      <dl>
        <dt>主子关系</dt>
        <dd>{{ account.level === '独立账户' ? '待归类' : account.level }}</dd>

        <dt>账户类型</dt>
        <dd>{{ account.type }}</dd>
        <dt>账户状态</dt>
        <dd>{{ statusLabel(account.status) }}</dd>
        <dt v-if="account.level === '子账户'">上级主账户</dt>
        <dd v-if="account.level === '子账户'">
          {{ account.parentHidden ? '无权查看' : account.parent || '未提供' }}
        </dd>
        <dt>开户模板</dt>
        <dd>{{ account.template ? account.template + ' · v' + account.templateVersion : '未使用' }}</dd>
      </dl>
      <div class="toolbar">
        <h3>IF 旧模拟草稿</h3>
        <span class="grow" />
        <button
          v-if="mutable && account.status !== '已停用'"
          class="link"
          @click="emit('change', { kind: 'copy', account })"
        >
          复制模拟草稿
        </button>
      </div>
      <p class="muted">{{ draftNote }}</p>
      <dl>
        <template v-for="(label, key) in rates" :key="key"
          ><dt>{{ label }}</dt>
          <dd class="num">{{ account[key] }}%</dd></template
        >
      </dl>
      <div class="toolbar">
        <RouterLink class="link" :to="{ path: '/accounts', query: { id: account.id } }"
          >账户概览</RouterLink
        >
        <RouterLink
          v-if="session.can('funds.read')"
          class="link"
          :to="{ path: '/funds', query: { account: account.id } }"
          >分币种资金</RouterLink
        >
        <RouterLink
          v-if="session.can('mandates.read')"
          class="link"
          :to="{ path: '/mandates', query: { account: account.id } }"
          >交易权限</RouterLink
        >
        <RouterLink
          v-if="session.can('rates.read')"
          class="link"
          :to="{ path: '/rates', query: { account: account.id } }"
          >费率管理</RouterLink
        >
      </div>
    </template>
    <template v-else-if="tab === '交易员与旧关联'">
      <p v-if="profile.bindingsLocked" role="status" class="warn">
        部分资金账户超出可见范围，无法修改绑定。
      </p>
      <button v-else-if="mutable" class="link" @click="emit('change', { kind: 'bindings', profile })">
        编辑绑定
      </button>
      <dl>
        <dt>交易员编号</dt>
        <dd>{{ bindings.traders.join('、') || '未绑定' }}</dd>
        <template v-if="bindings.funds.length || profile.bindingsLocked"
          ><dt>旧资金关联</dt>
          <dd>
            {{ bindings.funds.join('、') || (profile.bindingsLocked ? '无可见账户' : '未绑定') }}
          </dd></template
        >
      </dl>
      <template v-if="bindings.counters.length"
        ><h3>旧柜台映射</h3>
        <div class="scroll">
          <table aria-label="外部柜台映射">
            <thead>
              <tr>
                <th>柜台</th>
                <th>外部账户号</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="c in bindings.counters" :key="c.counter + '|' + c.external">
                <td>{{ c.counter }}</td>
                <td>{{ c.external }}</td>
              </tr>
              <tr v-if="!bindings.counters.length">
                <td colspan="2" class="muted">未绑定柜台</td>
              </tr>
            </tbody>
          </table>
        </div>
      </template>
      <p class="muted">交易员编号用于业务关系，与管理用户的登录权限独立。</p>
    </template>
    <template v-else>
      <p class="muted">仅管理离线模拟终端，时间为北京时间。</p>
      <div v-for="terminal in profile.terminals" :key="terminal.id" class="device">
        <div class="toolbar">
          <strong>{{ terminal.name }} · {{ terminal.id }}</strong>
          <span :class="{ positive: terminal.online, negative: !terminal.enabled }">{{
            terminal.enabled ? (terminal.online ? '在线' : '离线') : '已禁用'
          }}</span>
        </div>
        <p>最近登录　{{ terminal.lastLogin ? timestamp(terminal.lastLogin) : '暂无记录' }}</p>
        <div class="toolbar" v-if="mutable">
          <button
            v-if="terminal.online"
            class="link negative"
            @click="emit('change', { kind: 'terminal', account, terminal, action: 'revoke' })"
          >
            强制下线
          </button>
          <button
            class="link"
            @click="
              emit('change', {
                kind: 'terminal',
                account,
                terminal,
                action: terminal.enabled ? 'disable' : 'enable',
              })
            "
          >
            {{ terminal.enabled ? '禁用终端' : '启用终端' }}
          </button>
        </div>
      </div>
      <p v-if="!profile.terminals.length" class="muted">暂无模拟终端</p>
      <h3>最近登录记录 <small>最多 50 条</small></h3>
      <div class="scroll">
        <table aria-label="模拟登录记录">
          <thead>
            <tr>
              <th>时间</th>
              <th>终端</th>
              <th>事件</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="(entry, i) in profile.events" :key="i">
              <td>{{ timestamp(entry.at) }}</td>
              <td>{{ entry.terminal }}</td>
              <td>{{ entry.action }}</td>
            </tr>
            <tr v-if="!profile.events.length">
              <td colspan="3" class="muted">暂无登录记录</td>
            </tr>
          </tbody>
        </table>
      </div>
    </template>
  </div>
</template>
<style scoped>
.profile-sheet {
  overflow-wrap: anywhere;
}
.top {
  margin-bottom: 16px;
}
nav {
  display: flex;
  gap: 20px;
  margin-bottom: 15px;
  border-bottom: 1px solid var(--line);
}
nav button {
  min-height: 42px;
  white-space: nowrap;
  color: var(--text);
  border-bottom: 2px solid transparent;
}
nav button[aria-pressed='true'] {
  color: var(--accent);
  border-color: var(--accent);
  font-weight: 600;
}
dl {
  display: grid;
  grid-template-columns: auto minmax(0, 1fr);
  gap: 13px 12px;
  margin: 16px 0 24px;
}
dt {
  color: var(--muted);
}
dd {
  text-align: right;
  margin: 0;
  font-weight: 550;
}
.device {
  border: 1px solid var(--line);
  border-radius: 9px;
  padding: 12px;
  margin: 10px 0;
}
p {
  font-size: 13px;
  line-height: 1.65;
  margin: 6px 0;
}
h3 {
  margin: 12px 0;
}
.scroll {
  overflow-x: auto;
}
table {
  border-collapse: collapse;
  font-size: 13px;
  width: 100%;
  white-space: nowrap;
  text-align: left;
}
th,
td {
  height: 37px;
  padding: 0 9px;
  border-bottom: 1px solid var(--line);
}
th {
  font-size: 12px;
  background: var(--soft);
  font-weight: 500;
  color: var(--text);
}
</style>
