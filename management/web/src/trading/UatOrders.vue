<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { timestamp } from '../format'
import { useRead } from '../useRead'

const sources = { client: '客户端', platform: '交易平台', counter: '模拟柜台' }
type OrderEvent = {
  source: keyof typeof sources
  day: string
  symbol: string
  ref: string
  sys: string
  side: string
  priceTicks: string
  lots: string
  filled: string
  state: string
  line: number
}
type Report = {
  run: string
  checkedAt: string
  source: 'offline' | 'simulator' | 'qt' | 'qt-simulator' | 'qt-replay'
  stage?: 'STARTING' | 'BLOCKED' | 'WAITING' | 'INSERTING' | 'WORKING' | 'CANCELING' | 'CANCELED'
  signed: false
  readOnly: true
  orders: Record<string, { working: OrderEvent; canceled: OrderEvent }[]>
}

const open = shallowRef(false)
const url = computed(() => (open.value ? '/api/uat/orders' : ''))
const { data, error, refresh } = useRead<Report>(url, true, 3000)
const isMirror = (source?: Report['source']) =>
  source === 'qt' || source === 'qt-simulator' || source === 'qt-replay'
const qt = computed(() => isMirror(data.value?.source))
const replay = computed(() => data.value?.source === 'qt-replay')
const labels = {
  offline: '离线模拟',
  simulator: '外部模拟站点',
  qt: 'Qt 离线模拟 · 自动核对',
  'qt-simulator': 'Qt 外部模拟站点 · 自动核对',
  'qt-replay': 'Qt 历史回放 · 仅核对历史记录',
}
const status = computed(() => {
  switch (data.value?.stage) {
    case 'STARTING':
      return '等待平台登录 · 暂不可报单'
    case 'BLOCKED':
      return data.value?.source === 'qt-simulator'
        ? '合约交易状态未确认 · 禁止报单'
        : '合约交易状态缺失 · 未预占，禁止报单'
    case 'WAITING':
      if (replay.value) return '等待回放'
      return data.value?.source === 'qt-simulator' ? '等待模拟站点状态' : '等待 Qt 报单'
    case 'INSERTING':
      return '已提交 · 等待回报'
    case 'WORKING':
      return replay.value ? '历史三方记录一致 · 当时已报' : '三方记录一致 · 已报 · 排队中'
    case 'CANCELING':
      return '撤单待确认'
    default:
      return '三方记录一致 · ' + orders.value.length + ' 笔已撤'
  }
})
// Schedule only after a validated response. Closing, an error or an expired
// session discards the old rows and stops the polling loop.
watch([open, data], ([visible, report], _, cleanup) => {
  if (!visible || !isMirror(report?.source)) return
  const timer = window.setTimeout(refresh, 500)
  cleanup(() => window.clearTimeout(timer))
})
const orders = computed(() =>
  Object.entries(data.value?.orders ?? {}).map(([vendor, records]) => ({
    vendor,
    records,
    order: records[0].working,
  })),
)
</script>

<template>
  <el-button @click="open = true">UAT 报撤核对</el-button>
  <el-dialog v-if="open" v-model="open" title="UAT 报撤核对" width="min(920px,95vw)" top="5vh">
    <div class="notice toolbar">
      <span class="grow"
        >只读 ·
        {{
          qt ? '本机三方回报' : '三份文件'
        }}未签名，无法证明来源或时效。核对结果不作为正式入账、解冻或授权依据。</span
      >
      <el-button :disabled="!data && !error" @click="refresh">重新核对</el-button>
    </div>
    <p v-if="error" class="negative" role="alert">核对失败 · {{ error }}</p>
    <template v-else-if="data">
      <div class="toolbar overview">
        <strong>{{ labels[data.source] }} · 批次 {{ data.run }}</strong>
        <span class="muted">{{ timestamp(data.checkedAt) }} 北京时间核对</span>
        <span :class="data.stage === 'BLOCKED' ? 'negative' : 'positive'" role="status">{{
          status
        }}</span>
      </div>
      <section v-for="{ vendor, order, records } in orders" :key="vendor" class="order">
        <h3>{{ vendor }}　{{ order.symbol }}</h3>
        <dl>
          <div>
            <dt>交易日</dt>
            <dd>{{ order.day }}</dd>
          </div>
          <div>
            <dt>报单引用</dt>
            <dd>{{ order.ref }}</dd>
          </div>
          <div>
            <dt>柜台系统号</dt>
            <dd>
              <code>{{ order.sys }}</code>
            </dd>
          </div>
          <div>
            <dt>方向 / 手数</dt>
            <dd>{{ order.side }} / {{ order.lots }}</dd>
          </div>
          <div>
            <dt>价格（跳）</dt>
            <dd>{{ order.priceTicks }}</dd>
          </div>
          <div>
            <dt>成交（手）</dt>
            <dd>{{ order.filled }}</dd>
          </div>
        </dl>
        <div class="records">
          <table :aria-label="vendor + ' 三方记录'">
            <thead>
              <tr>
                <th scope="col">来源</th>
                <th scope="col">已报</th>
                <th scope="col">已撤</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="{ working, canceled } in records" :key="working.source">
                <th scope="row">
                  {{ sources[working.source] }}
                  <span>{{ replay ? '回放' : qt ? '实时' : working.source + '.tsv' }}</span>
                </th>
                <td>
                  {{ working.state }} <span>第 {{ working.line }} 行</span>
                </td>
                <td>
                  <template v-if="canceled.line"
                    >{{ canceled.state }} <span>第 {{ canceled.line }} 行</span></template
                  >
                  <template v-else>尚无撤单回报</template>
                </td>
              </tr>
            </tbody>
          </table>
        </div>
      </section>
    </template>
    <p v-else role="status">正在读取指定批次的三方记录…</p>
  </el-dialog>
</template>

<style scoped>
.notice {
  line-height: 1.6;
  padding: 10px 12px;
  background: var(--soft);
  margin-bottom: 14px;
}
.overview {
  justify-content: space-between;
  overflow-wrap: anywhere;
}
.order {
  border-top: 1px solid var(--line);
  margin-top: 16px;
  font-variant-numeric: tabular-nums;
}
.order h3 {
  margin: 14px 0;
  color: var(--ink);
  overflow-wrap: anywhere;
}
.order dl {
  display: flex;
  flex-wrap: wrap;
  gap: 12px 20px;
  justify-content: space-between;
}
.order dt,
.records span {
  color: var(--muted);
  font-size: 13px;
}
.order dd {
  margin: 5px 0 0;
  color: var(--ink);
  font-weight: 600;
}
.order code {
  white-space: pre;
  border: 1px solid var(--line);
  border-radius: 3px;
  padding: 1px 4px;
}
.records {
  overflow: auto;
}
.records table {
  width: 100%;
  border-collapse: collapse;
  text-align: left;
}
.records td,
.records th {
  white-space: nowrap;
  padding: 7px 10px;
  text-align: left;
  border-bottom: 1px solid var(--line);
}
.records thead {
  background: var(--soft);
}
.records tbody th {
  font-weight: 500;
}
@media (max-width: 620px) {
  .records span {
    display: block;
  }
  .records td,
  .records th {
    padding: 6px 4px;
    font-size: 12px;
  }
}
</style>
