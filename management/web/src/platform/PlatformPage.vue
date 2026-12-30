<script setup lang="ts">
import BusinessRows from '../BusinessRows.vue'
import { computed, ref } from 'vue'
import { api, errorText } from '../api'
import { timestamp } from '../format'
import { useSession } from '../session'
import { useLiveRefresh } from '../live'
import { useRead } from '../useRead'

type Evidence = {
  segment: number
  revision: number
  cutoff: number
  published: number
  archive: number
  verified: number
  receiver?: number
  consumer: number
  order: number
  fill: number
  price: number
  lots: number
  receipt: string
}
const states = {
  prepared: '已准备',
  unknown: '结果未决',
  confirmed: '已确认',
  conflict: '凭据冲突',
  rejected: '已拒绝',
}
type Entry = {
  day: string
  state: keyof typeof states
  by: string
  requestedAt: string
  observedAt?: string
  reason: string
  evidence?: Evidence
}
const session = useSession(),
  page = ref(1)
const { data, error, refresh } = useRead<{ configured: boolean; items: Entry[]; more: boolean }>(
  computed(() => '/api/platform?page=' + page.value),
  true,
)
const { connected } = useLiveRefresh(refresh)
const day = ref(session.user?.businessDay ?? '2026-12-23'),
  reason = ref(''),
  selected = ref(''),
  busy = ref(false)
const notice = ref(''),
  failure = ref(''),
  dialog = ref(false)
const command = ref<{ day: string; reason: string; capture: boolean }>()
const current = computed(
  () => data.value?.items.find((row) => row.day === selected.value) ?? data.value?.items[0],
)
const proof = computed(() => current.value?.evidence)
const writable = computed(() => session.can('platform.run'))
const ready = computed(() => !busy.value && !!data.value?.configured && !!reason.value.trim())
function prepare(target: string, capture: boolean) {
  if (!ready.value || !target) return
  command.value = { day: target, reason: reason.value.trim(), capture }
  notice.value = failure.value = ''
  dialog.value = true
}
async function run() {
  if (busy.value || !command.value) return
  const { day, reason: why, capture } = command.value
  busy.value = true
  dialog.value = false
  try {
    await api('/api/platform/' + (capture ? 'capture' : 'observe'), {
      method: 'POST',
      body: JSON.stringify({ day, reason: why }),
    })
    notice.value = capture ? '已采集模拟日，尚未提交结算' : '已核验最新凭据'
    if (capture) page.value = 1
    selected.value = day
    reason.value = ''
  } catch (e) {
    failure.value = errorText(e)
  } finally {
    busy.value = false
    refresh()
  }
}
</script>
<template>
  <div class="stack source">
    <section class="panel">
      <header class="phead">
        <strong>离线模拟源 · SIMX</strong>
        <div class="toolbar">
          <span :class="data?.configured ? 'muted' : 'warn'">{{
            data?.configured ? '本机 gRPC 套接字已配置' : '未检测到模拟源'
          }}</span>
          <span :class="connected ? 'positive' : 'muted'">{{
            connected ? '更新通知已连接' : '通知未连接'
          }}</span>
          <button class="btn" @click="refresh">刷新</button>
        </div>
      </header>
      <form v-if="writable" class="toolbar entry" @submit.prevent="prepare(day, true)">
        <label
          >模拟交易日 <input v-model="day" type="date" required min="2000-01-01" max="2099-12-31"
        /></label>
        <input
          v-model="reason"
          aria-label="操作原因"
          class="reason"
          maxlength="200"
          placeholder="填写采集或核验原因"
          required
          :disabled="busy"
        />
        <button type="submit" class="btn primary" :disabled="!ready || !day">采集模拟日</button>
      </form>
      <p class="muted">
        每日仅可采集一次。核验只查询原结果，未决时保持冻结。平台持仓与资金独立于管理账簿。
      </p>
      <p v-if="failure || error" role="alert" class="warn">{{ failure || error }}</p>
      <p v-if="notice || busy" role="status" class="positive">
        {{ busy ? '正在核对平台凭据…' : notice }}
      </p>
      <div class="scroll">
        <table aria-label="平台接入记录">
          <thead>
            <tr>
              <th>模拟交易日</th>
              <th>消费状态</th>
              <th>操作</th>
              <th>合约</th>
              <th>共享截止</th>
              <th>发起人</th>
              <th>最近核验 · 北京时间</th>
              <th>采集原因</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="row in data?.items" :key="row.day" :class="{ chosen: row.day === current?.day }">
              <td>
                <button class="link" @click="selected = row.day">{{ row.day }}</button>
              </td>
              <td
                :class="row.state === 'confirmed' ? 'positive' : row.state === 'prepared' ? '' : 'warn'"
              >
                {{ states[row.state] }}
              </td>
              <td>
                <div class="toolbar">
                  <button
                    v-if="writable"
                    class="link"
                    :disabled="!ready"
                    @click="prepare(row.day, false)"
                  >
                    核验回执
                  </button>
                  <RouterLink
                    v-if="row.evidence && session.can('trades.read')"
                    class="link"
                    :to="{
                      path: '/trading',
                      query: { kind: 'orders', source: 'platform', day: row.day, account: '8001012' },
                    }"
                    >查看交易</RouterLink
                  >
                </div>
              </td>
              <td>{{ row.evidence ? 'DEMO99' : '不可用' }}</td>
              <td>{{ row.evidence?.cutoff ?? '不可用' }}</td>
              <td>{{ row.by }}</td>
              <td>{{ row.observedAt ? timestamp(row.observedAt) : '未核验' }}</td>
              <td class="why">{{ row.reason }}</td>
            </tr>
            <tr v-if="!data?.items.length">
              <td colspan="8" class="empty muted">
                {{ error ? '读取失败' : data ? '暂无采集记录' : '正在查询…' }}
              </td>
            </tr>
          </tbody>
        </table>
      </div>
      <footer class="pager">
        <span>第 {{ page }} 页</span>
        <div class="toolbar">
          <button class="btn" :disabled="page === 1" @click="page--">上一页</button
          ><button class="btn" :disabled="!data?.more" @click="page++">下一页</button>
        </div>
      </footer>
    </section>
    <section v-if="current" class="panel">
      <header class="phead">
        <strong>{{ current.day }} · 原始凭据</strong
        ><span class="muted">采集请求 {{ timestamp(current.requestedAt) }} 北京时间</span>
      </header>
      <template v-if="proof">
        <dl>
          <div
            v-for="(value, label) in {
              段编号: proof.segment,
              来源版本: proof.revision,
              已发布: proof.published,
              主归档确认: proof.archive,
              回演核对: proof.verified,
              异机确认: proof.receiver ?? 0,
              消费者: proof.consumer,
              独立回执: proof.receipt === '0' ? '未确认' : proof.receipt,
            }"
            :key="label"
          >
            <dt>{{ label }}</dt>
            <dd>{{ value }}</dd>
          </div>
        </dl>
        <p>
          8001012 · DEMO99　买开 {{ proof.lots }} 手 @ {{ proof.price }}　原委托
          {{ proof.order }}　原成交 {{ proof.fill }}
        </p>
        <p class="muted">
          模拟时钟按纽约当地 10:00 展示。异机确认序号为 0 表示没有异机确认。消费回执单独核验。
        </p>
      </template>
      <p v-else class="warn">尚未获得原始凭据，禁止重发。</p>
    </section>
    <el-dialog
      v-model="dialog"
      :title="command?.capture ? '采集模拟日' : '核验原始回执'"
      width="min(440px,94vw)"
      destroy-on-close
    >
      <template v-if="command">
        <strong>{{ command.day }} · SIMX</strong>
        <p>
          {{
            command.capture
              ? '创建独立模拟段，采集已封存的委托及成交。操作将登记审计记录。'
              : '读取原有凭据并比对来源及截止，不提交新任务。'
          }}
        </p>
        <p>操作原因　{{ command.reason }}</p>
      </template>
      <template #footer
        ><button class="btn" @click="dialog = false">取消</button>
        <button class="btn primary" :disabled="busy" @click="run">
          {{ command?.capture ? '确认采集' : '确认核验' }}
        </button></template
      >
    </el-dialog>

    <BusinessRows page="platform" />
  </div>
</template>
<style scoped>
.source {
  font-size: 13px;
  font-variant-numeric: tabular-nums;
}
.phead,
.entry {
  padding-block: 12px;
}
.entry,
p {
  padding-inline: var(--pad);
}
p {
  line-height: 1.6;
  overflow-wrap: anywhere;
  margin: 0 0 14px;
}
.entry {
  border-top: 1px solid var(--line);
}
input {
  height: 34px;
  min-width: 0;
  padding: 0 10px;
  border: 1px solid var(--line);
  border-radius: 6px;
  color: inherit;
  background: var(--paper);
}
.reason {
  flex: 1 1 210px;
}
table {
  border-collapse: collapse;
  width: 100%;
  text-align: left;
  white-space: nowrap;
}
th,
td {
  padding: 2px 14px;
  height: 37px;
  border-block: 1px solid var(--line);
}
th {
  color: var(--muted);
  background: var(--soft);
  font-weight: 500;
}
.chosen {
  background: #eff5ff;
}
.empty {
  height: 96px;
}
.why {
  white-space: normal;
  min-width: 138px;
  max-width: 360px;
  overflow-wrap: anywhere;
}
dl {
  margin: 0 0 14px;
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 1px;
  background: var(--line);
  border-block: 1px solid var(--line);
}
dl div {
  background: var(--paper);
  padding: 12px var(--pad);
}
dt {
  color: var(--muted);
  font-size: 12px;
}
dd {
  margin: 4px 0 0;
  font-size: 16px;
  font-weight: 600;
  overflow-wrap: anywhere;
}
@media (max-width: 770px) {
  dl {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
}
</style>
