<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { RefreshCw, BellRing } from '@lucide/vue'
import { useRead } from '../useRead'
import { useLiveRefresh } from '../live'
import { useSession } from '../session'
import { timestamp } from '../format'
import { notifications, terminalText, statuses, type AccountConnection, type Monitor } from './model'
import RunDiagnostics from './RunDiagnostics.vue'
import TelemetryPanel from './TelemetryPanel.vue'

defineProps<{ admin: boolean; page: string }>()
const session = useSession()
const mode = shallowRef<'overview' | 'accounts' | 'history'>('overview')
const q = shallowRef(''),
  query = shallowRef(''),
  status = shallowRef('')
const selectedPage = shallowRef(1),
  accountPage = shallowRef(1)
const url = computed(
  () =>
    '/api/monitor?' +
    new URLSearchParams({ status: status.value, page: String(selectedPage.value), size: '10' }),
)
const { data, error, refresh } = useRead<Monitor>(url, true)
const accountUrl = computed(() =>
  mode.value === 'accounts' && session.can('accounts.read')
    ? '/api/monitor/accounts?' +
      new URLSearchParams({ q: query.value, page: String(accountPage.value), size: '10' })
    : '',
)
const {
  data: accounts,
  error: accountError,
  refresh: refreshAccounts,
} = useRead<{ total: number; items: AccountConnection[] }>(accountUrl, true)
const snapshot = computed(() => data.value?.snapshot)
const notices = computed(() =>
  snapshot.value ? notifications(snapshot.value.alerts, snapshot.value.config.alerts) : [],
)
const missing = computed(() => snapshot.value?.rows.filter((i) => i.status === 'missing').length)
watch(status, () => {
  selectedPage.value = 1
})
function update() {
  refresh()
  if (accountUrl.value) refreshAccounts()
}
function search() {
  accountPage.value = 1
  query.value = q.value
  refreshAccounts()
}
const { connected } = useLiveRefresh(update)
</script>
<template>
  <div class="stack monitor">
    <section class="panel">
      <div class="phead">
        <div class="toolbar">
          <span :class="connected ? 'ok' : 'muted'">{{
            connected ? '管理订阅已连接' : '自动刷新不可用'
          }}</span>
          <span class="muted num" v-if="snapshot">查询于 {{ timestamp(snapshot.at) }}（北京）</span>
        </div>
        <div class="toolbar">
          <router-link class="link" to="/policy">监控参数</router-link>
          <router-link class="link" to="/platform">平台核验</router-link>
          <el-button :icon="RefreshCw" aria-label="刷新运行监控" @click="update" />
        </div>
      </div>
      <template v-if="snapshot">
        <div class="summary num">
          <div>
            <span>最近采样心跳</span
            ><strong>{{ snapshot.heartbeat ? timestamp(snapshot.heartbeat) : '尚未采样' }}</strong>
          </div>
          <div>
            <span>管理服务堆对象</span><strong>{{ (snapshot.heap / 1048576).toFixed(2) }} MiB</strong>
          </div>
          <div>
            <span>本次告警</span
            ><strong :class="{ warning: snapshot.alerts.length }"
              >{{ snapshot.alerts.length }} 项</strong
            >
          </div>
          <div>
            <span>缺少观测依据</span><strong>{{ missing }} 项</strong>
          </div>
          <div>
            <span>管理参数</span
            ><strong>{{ snapshot.version ? 'v' + snapshot.version : '程序默认' }}</strong>
          </div>
        </div>
        <div v-if="notices.length" role="status" class="notices">
          <p v-for="n in notices" :key="n.code" :class="n.severity">
            <BellRing :size="15" />{{ n.summary }}
          </p>
        </div>
      </template>
      <div class="empty" v-else role="status">{{ error || '正在读取运行状态…' }}</div>
    </section>
    <section class="panel">
      <div class="phead">
        <nav class="toolbar" aria-label="运行监控分类">
          <button :aria-pressed="mode === 'overview'" @click="mode = 'overview'">运行概览</button>
          <button
            v-if="session.can('accounts.read')"
            :aria-pressed="mode === 'accounts'"
            @click="mode = 'accounts'"
          >
            账户连接
          </button>
          <button :aria-pressed="mode === 'history'" @click="mode = 'history'">告警记录</button>
        </nav>
        <form class="toolbar" v-if="mode === 'accounts'" @submit.prevent="search">
          <input aria-label="账户编号前缀" placeholder="账户编号前缀" maxlength="32" v-model.trim="q" />
          <el-button native-type="submit">查询</el-button>
        </form>
        <select aria-label="告警状态" v-if="mode === 'history'" v-model="status">
          <option value="">全部告警</option>
          <option value="open">持续中</option>
          <option value="closed">已结束</option>
        </select>
      </div>
      <template v-if="mode === 'overview' && snapshot">
        <div class="scroll">
          <table aria-label="管理与平台监控">
            <thead>
              <tr>
                <th>检查项</th>
                <th>状态</th>
                <th>观测值</th>
                <th>数据来源与范围</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="row in snapshot.rows" :key="row.name">
                <td class="code">{{ row.name }}</td>
                <td>
                  <span class="status" :class="row.status">{{ statuses[row.status] }}</span>
                </td>
                <td>{{ row.value }}</td>
                <td class="muted">{{ row.source }}</td>
              </tr>
            </tbody>
          </table>
        </div>
        <p class="foot">
          上表为管理服务与独立离线采集记录。历史归档和本机状态不能证明实时交易链路或异机接管正常。
        </p>
      </template>
      <template v-else-if="mode === 'accounts'">
        <div v-if="accounts" class="scroll">
          <table aria-label="账户连接概况">
            <thead>
              <tr>
                <th>账户</th>
                <th>模拟终端在线 / 总数</th>
                <th>柜台绑定记录</th>
                <th>柜台实际连接</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="a in accounts.items" :key="a.id">
                <td>{{ a.id }}</td>
                <td>{{ terminalText(a) }}</td>
                <td>{{ a.counters }}</td>
                <td class="muted">不可用</td>
              </tr>
            </tbody>
          </table>
        </div>
        <p v-if="!accounts?.items.length" class="empty">
          {{ accountError || (accounts ? '无匹配账户' : '查询中…') }}
        </p>
        <div v-if="accounts && accounts.total > 10" class="pager">
          <span>共 {{ accounts.total }} 户</span>
          <el-pagination
            v-model:current-page="accountPage"
            :page-size="10"
            :total="accounts.total"
            size="small"
            :pager-count="5"
            layout="prev,pager,next"
          />
        </div>
        <p class="foot">模拟终端登录与柜台绑定仅用于账户管理，未收到柜台心跳。</p>
      </template>
      <template v-else-if="mode === 'history' && data">
        <div class="scroll">
          <table aria-label="告警历史">
            <thead>
              <tr>
                <th>等级</th>
                <th>告警内容</th>
                <th>首次采样</th>
                <th>结束时间</th>
                <th>触发版本</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="i in data.items" :key="i.id">
                <td :class="i.severity">{{ statuses[i.severity] }}</td>
                <td>{{ i.summary }}</td>
                <td>{{ timestamp(i.openedAt) }}</td>
                <td>{{ i.closedAt ? timestamp(i.closedAt) : '持续中' }}</td>
                <td>{{ i.version ? 'v' + i.version : '程序默认' }}</td>
              </tr>
            </tbody>
          </table>
        </div>
        <div v-if="!data.total" class="empty">暂无匹配的采样告警</div>
        <div v-if="data.total > 10" class="pager">
          <span>共 {{ data.total }} 条</span>
          <el-pagination
            v-model:current-page="selectedPage"
            :page-size="10"
            :total="data.total"
            size="small"
            :pager-count="5"
            layout="prev,pager,next"
          />
        </div>
        <p class="foot">
          北京时间 · 采样历史与本次查询分开记录。页面通知显示{{
            data.snapshot.config.alerts
          }}，已结束告警保留 {{ data.snapshot.config.retainDays }} 天。
        </p>
      </template>
    </section>
    <RunDiagnostics v-if="session.admin && session.user?.dataProfile === 'runtime'" />
    <TelemetryPanel
      v-if="session.user?.dataProfile !== 'runtime' || session.user?.role !== 'operator'"
    />
  </div>
</template>
<style scoped>
@import '../operations/table.css';
.monitor {
  font-size: 13px;
  line-height: 1.6;
  color: var(--text);
  overflow-wrap: anywhere;
}
.phead {
  padding-block: 11px;
}
.summary {
  display: grid;
  grid-template-columns: 1.35fr repeat(4, 1fr);
  gap: 14px;
  padding: 8px var(--pad) 18px;
}
.summary span {
  display: block;
  color: var(--muted);
  font-size: 12px;
}
.summary strong {
  font-weight: 600;
  font-size: clamp(15px, 1.3vw, 20px);
  color: var(--ink);
}
.notices {
  margin: 0 var(--pad) 15px;
  padding: 10px 14px;
  background: #fff7e8;
  border-radius: 8px;
}
.notices p {
  display: flex;
  align-items: center;
  gap: 8px;
}
.notices svg {
  flex-shrink: 0;
}
.status {
  display: inline-flex;
  align-items: center;
  gap: 6px;
}
.status:before {
  content: '';
  width: 6px;
  height: 6px;
  border-radius: 50%;
  background: currentColor;
}
.ok {
  color: #087762;
}
.info {
  color: var(--accent);
}
.missing {
  color: var(--muted);
}
.critical {
  color: var(--down);
}
.warning,
.summary strong.warning {
  color: #925114;
}
nav button {
  padding: 6px 10px;
  border-radius: 6px;
}
nav button[aria-pressed='true'] {
  color: var(--accent);
  font-weight: 600;
  background: var(--hi);
}
input,
select {
  background: var(--paper);
  border: 1px solid #d9e1ec;
  border-radius: 7px;
  height: 33px;
  padding: 0 8px;
  max-width: 100%;
}
.foot {
  font-size: 12px;
  color: var(--muted);
  padding: 12px var(--pad);
}
@media (max-width: 1020px) {
  .summary {
    grid-template-columns: repeat(3, minmax(0, 1fr));
  }
}
@media (max-width: 690px) {
  .summary {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
  .summary div:first-child {
    grid-column: span 2;
  }
  nav.toolbar {
    gap: 4px;
  }
}
</style>
