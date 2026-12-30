<script setup lang="ts">
import BusinessRows from '../BusinessRows.vue'
import { computed, ref, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import { useRead } from '../useRead'
import { useSession } from '../session'
import { useLiveRefresh } from '../live'
import { api, errorText } from '../api'
import { money, timestamp } from '../format'
import { downloadFile } from '../shared/download'
import { FileDown, RefreshCw } from '@lucide/vue'

const states = {
  prepared: '可申请',
  pending: '待复核',
  approved: '待提交',
  declined: '已驳回',
  unknown: '未决冻结',
  conflict: '凭据冲突',
  rejected: '消费方拒绝',
  confirmed: '已确认',
}
const labels = {
  opening: '期初权益',
  turnover: '成交额',
  fee: '手续费',
  margin: '占用保证金',
  equity: '结算权益',
  available: '可用资金',
}
const actions = {
  request: '申请结算',
  approve: '通过复核',
  decline: '驳回申请',
  submit: '提交结算',
  resolve: '查证原回执',
}
type Action = keyof typeof actions
type Item = {
  day: string
  state: keyof typeof states
  id: string
  reason: string
  by: string
  requested?: string
  reviewer: string
  reviewNote: string
  reviewed?: string
  submitted?: string
  submitter: string
  confirmed?: string
  evidence?: {
    generation: number
    revision: number
    cutoff: number
    receipt: string
    consumer: number
    payload: number
    order: number
    fill: number
    verified: number
    archive: number
  }
  amounts?: Record<keyof typeof labels, string>
  verified: boolean
}
const route = useRoute(),
  router = useRouter(),
  session = useSession()
const focus = ref('')
watch(
  () => route.query.id,
  (id) => {
    focus.value = typeof id === 'string' ? id : ''
  },
  { immediate: true },
)
function resetFocus() {
  void router.replace({ path: route.path, query: { ...route.query, id: undefined, day: undefined } })
  focus.value = ''
  filter.value = ''
  page.value = 1
}
const filter = ref(''),
  selected = ref(''),
  page = ref(1)
watch(
  () => route.query.day,
  (day) => {
    filter.value = typeof day === 'string' ? day : ''
  },
  { immediate: true },
)
watch(filter, () => {
  page.value = 1
  selected.value = ''
})
const url = computed(
  () =>
    '/api/release?page=' +
    page.value +
    '&day=' +
    encodeURIComponent(filter.value) +
    '&id=' +
    encodeURIComponent(focus.value),
)
const { data, error, refresh } = useRead<{ items: Item[]; more: boolean }>(url, true)
const { connected } = useLiveRefresh(refresh)
const current = computed(
  () => data.value?.items.find((row) => row.day === selected.value) ?? data.value?.items[0],
)
const reason = ref(''),
  dialog = ref(false),
  busy = ref(false),
  notice = ref(''),
  failure = ref('')
const decision = ref<{ operation: Action; row: Item }>()
function available(row: Item): Action[] {
  if (!row.evidence) return []
  const write = session.can('settlement.write'),
    run = write && session.can('platform.run')
  if (row.state === 'unknown' && row.id && run) return ['resolve']
  if (row.state === 'pending' && session.can('review') && row.by !== session.user?.username)
    return row.verified ? ['approve', 'decline'] : ['decline']
  if (!row.verified) return []
  if (write && (row.state === 'prepared' || (row.state === 'declined' && !focus.value)))
    return ['request']
  if (run && row.state === 'approved' && row.reviewer !== session.user?.username) return ['submit']
  return []
}
function open(row: Item, operation: Action) {
  decision.value = { operation, row }
  reason.value = ''
  dialog.value = true
  notice.value = failure.value = ''
}
async function execute() {
  if (!decision.value || busy.value || !reason.value.trim()) return
  const { operation, row } = decision.value
  if (!row.evidence) return
  busy.value = true
  dialog.value = false
  const review = operation === 'approve' || operation === 'decline'
  try {
    const reply = await api<{ state: Item['state'] }>(
      '/api/release/' + (review ? 'review' : operation),
      {
        method: 'POST',
        body: JSON.stringify({
          day: row.day,
          id: operation === 'request' ? '' : row.id,
          reason: reason.value.trim(),
          generation: row.evidence.generation,
          cutoff: row.evidence.cutoff,
          approve: review ? operation === 'approve' : undefined,
        }),
      },
    )
    selected.value = row.day
    notice.value = row.day + ' · ' + states[reply.state]
  } catch (err) {
    failure.value = errorText(err)
  } finally {
    busy.value = false
    refresh()
  }
}
async function download(row: Item) {
  failure.value = ''
  busy.value = true
  try {
    await downloadFile('/api/release/statement?day=' + row.day, 'SIMX-' + row.day + '.csv')
  } catch (e) {
    failure.value = errorText(e)
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <div class="stack release">
    <section class="panel">
      <div class="phead">
        <strong>SIMX · 独立模拟结算</strong>
        <div class="toolbar">
          <label>结算日 <input v-model="filter" type="date" @change="focus = ''" /></label>
          <span v-if="focus">申请 #{{ focus }}</span
          ><button class="link" @click="resetFocus">全部日期</button>
          <el-button :icon="RefreshCw" aria-label="刷新结算记录" @click="refresh" />
          <RouterLink v-if="session.can('monitor.read')" class="btn" to="/platform">平台接入</RouterLink>
        </div>
      </div>
      <div class="intro">
        <span>仅结算完整核账的独立模拟段。申请人不能复核，复核人不能提交。未决时仅可查证。</span>
        <span :class="connected ? 'positive' : 'muted'">{{
          connected ? '更新通知已连接' : '手动刷新'
        }}</span>
      </div>
      <p role="alert" v-if="failure || error" class="warn">{{ failure || error }}</p>
      <p role="status" v-if="busy || notice">{{ busy ? '正在核对原始凭据…' : notice }}</p>
      <div class="scroll">
        <table aria-label="离线结算批次">
          <thead>
            <tr>
              <th>结算日</th>
              <th>进度</th>
              <th>操作</th>
              <th>申请号</th>
              <th>代际</th>
              <th>截止</th>
              <th>申请人</th>
              <th>复核人</th>
              <th>提交人</th>
              <th>确认时间 · 北京</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="row in data?.items" :key="row.day" :class="{ chosen: current?.day === row.day }">
              <td>
                <button class="link" @click="selected = row.day">{{ row.day }}</button>
              </td>
              <td :class="row.verified ? (row.state === 'confirmed' ? 'positive' : '') : 'warn'">
                {{ !row.verified && row.state !== 'unknown' ? '核账冻结' : states[row.state] }}
              </td>
              <td>
                <div class="toolbar">
                  <button
                    v-for="action in available(row)"
                    :key="action"
                    class="link"
                    :disabled="busy"
                    @click="open(row, action)"
                  >
                    {{ actions[action] }}
                  </button>
                  <button
                    v-if="row.confirmed && row.verified && session.can('settlement.export')"
                    class="link"
                    :disabled="busy"
                    @click="download(row)"
                  >
                    <FileDown :size="14" />导出结算单
                  </button>
                  <button v-if="!available(row).length" class="link" @click="selected = row.day">
                    详情
                  </button>
                </div>
              </td>
              <td>{{ row.id || '—' }}</td>
              <td>{{ row.evidence?.generation ?? '—' }}</td>
              <td>{{ row.evidence?.cutoff ?? '—' }}</td>
              <td>{{ row.by || '—' }}</td>
              <td>{{ row.reviewer || '—' }}</td>
              <td>{{ row.submitter || '—' }}</td>
              <td>{{ row.confirmed ? timestamp(row.confirmed) : '—' }}</td>
            </tr>
            <tr v-if="!data?.items.length">
              <td colspan="10" class="muted empty">
                {{ error ? '查询失败' : data ? '暂无该范围的独立模拟段，请先采集' : '正在查询…' }}
              </td>
            </tr>
          </tbody>
        </table>
      </div>
      <div class="pager">
        <span>第 {{ page }} 页</span>
        <div class="toolbar">
          <button class="btn" :disabled="page === 1" @click="page--">上一页</button
          ><button class="btn" :disabled="!data?.more" @click="page++">下一页</button>
        </div>
      </div>
    </section>
    <section v-if="current" class="panel">
      <div class="phead">
        <strong
          >{{ current.day }} · {{ current.confirmed && current.verified ? '结算单' : '结算核对' }} ·
          USD</strong
        >
        <div class="toolbar">
          <RouterLink
            class="link"
            :to="{
              path: '/trading',
              query: { source: 'platform', day: current.day, account: '8001012' },
            }"
            >核对交易</RouterLink
          >
          <RouterLink v-if="current.confirmed && current.verified" class="btn" to="/rollover"
            >检查日切</RouterLink
          >
        </div>
      </div>
      <template v-if="current.verified && current.amounts && current.evidence">
        <dl>
          <div v-for="(label, key) in labels" :key="key">
            <dt>{{ label }}</dt>
            <dd>{{ money(current.amounts[key]) }}</dd>
          </div>
        </dl>
        <p>8001012 · DEMO99　买开 1 手　成交 99 跳　每跳 0.01 USD　合约乘数 100</p>
        <p>
          主归档 {{ current.evidence.archive }}　回演核对 {{ current.evidence.verified }}　参数版本
          {{ current.evidence.revision }}　消费者 {{ current.evidence.consumer }}　核账载荷
          {{ current.evidence.payload }} 字节
        </p>
        <p v-if="current.confirmed" class="positive">
          独立回执 {{ current.evidence.receipt }} · {{ timestamp(current.confirmed) }} 北京时间
        </p>
        <p class="muted">
          本段仅核对开仓、定额保证金和手续费，成交额不扣本金。无平仓或汇兑。不会改变管理端人民币账户。
        </p>
      </template>
      <p v-else class="warn">未获得一致的账本与回执，冻结后续处理。请核对原模拟段和审计日志。</p>
      <div v-if="current.id" class="events">
        <p>
          申请　{{ current.by }} · {{ timestamp(current.requested!) }} 北京时间　{{ current.reason }}
        </p>
        <p v-if="current.reviewed">
          复核　{{ current.reviewer }} · {{ timestamp(current.reviewed) }} 北京时间　{{
            current.reviewNote
          }}
        </p>
        <p v-if="current.submitted">
          提交　{{ current.submitter }} · {{ timestamp(current.submitted) }} 北京时间
        </p>
      </div>
    </section>
    <el-dialog
      v-model="dialog"
      :title="decision ? actions[decision.operation] : ''"
      width="min(460px,94vw)"
      destroy-on-close
    >
      <template v-if="decision">
        <strong>{{ decision.row.day }} · SIMX · 截止 {{ decision.row.evidence?.cutoff }}</strong>
        <p v-if="decision.row.amounts">
          结算权益 {{ money(decision.row.amounts.equity) }} USD　手续费
          {{ decision.row.amounts.fee }} USD
        </p>
        <p v-if="decision.operation === 'submit'" class="warn">
          提交将写入独立模拟消费方。每个模拟段只能提交一次，失联后须先查证原回执。
        </p>
        <p v-if="decision.operation === 'resolve'">仅查证本次提交，保留原始截止和消费编号。</p>
        <el-input
          v-model="reason"
          aria-label="结算操作原因"
          type="textarea"
          :rows="3"
          placeholder="填写操作原因"
          maxlength="200"
          show-word-limit
        />
      </template>
      <template #footer
        ><button class="btn" @click="dialog = false">取消</button>
        <button class="btn primary" :disabled="busy || !reason.trim()" @click="execute">
          确认{{ decision ? actions[decision.operation] : '' }}
        </button></template
      >
    </el-dialog>

    <BusinessRows page="release" />
  </div>
</template>
<style scoped>
.release {
  font-size: 13px;
  font-variant-numeric: tabular-nums;
}
.phead {
  padding-block: 12px;
}
p,
.intro {
  line-height: 1.65;
  overflow-wrap: anywhere;
  margin: 0;
  padding: 0 var(--pad) 12px;
}
.intro {
  display: flex;
  justify-content: space-between;
  flex-wrap: wrap;
  color: var(--muted);
  gap: 10px;
}
input {
  color: inherit;
  background: white;
  height: 32px;
  padding: 0 8px;
  border: 1px solid var(--line);
  border-radius: 6px;
}
table {
  width: 100%;
  border-collapse: collapse;
  text-align: left;
  white-space: nowrap;
}
td,
th {
  padding: 0 14px;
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
  height: 78px;
}
dl {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 1px;
  background: var(--line);
  border-block: 1px solid var(--line);
  margin: 0 0 14px;
}
dl div {
  background: var(--paper);
  padding: 14px var(--pad);
}
dt {
  color: var(--muted);
  font-size: 12px;
}
dd {
  margin: 5px 0 0;
  font-weight: 600;
  font-size: 17px;
  overflow-wrap: anywhere;
}
.events {
  padding-top: 12px;
  border-top: 1px solid var(--line);
  color: var(--muted);
}
:deep(.el-dialog) p {
  padding: 8px 0;
}
@media (max-width: 680px) {
  dl {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
}
</style>
