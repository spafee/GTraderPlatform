<script setup lang="ts">
import { computed, shallowRef } from 'vue'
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
  source: 'offline' | 'simulator'
  signed: false
  readOnly: true
  orders: Record<string, { working: OrderEvent; canceled: OrderEvent }[]>
}

const open = shallowRef(false)
const url = computed(() => (open.value ? '/api/uat/orders' : ''))
const { data, error, refresh } = useRead<Report>(url)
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
        >只读 · 三份文件未签名，无法证明来源或时效。核对结果不作为正式入账、解冻或授权依据。</span
      >
      <el-button :disabled="!data && !error" @click="refresh">重新核对</el-button>
    </div>
    <p v-if="error" class="negative" role="alert">核对失败 · {{ error }}</p>
    <template v-else-if="data">
      <div class="toolbar overview">
        <strong
          >{{ data.source === 'offline' ? '离线模拟' : '外部模拟站点' }} · 批次 {{ data.run }}</strong
        >
        <span class="muted">{{ timestamp(data.checkedAt) }} 北京时间核对</span>
        <span class="positive" role="status">三方记录一致 · {{ orders.length }} 笔已撤</span>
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
                  {{ sources[working.source] }} <span>{{ working.source }}.tsv</span>
                </th>
                <td>
                  {{ working.state }} <span>第 {{ working.line }} 行</span>
                </td>
                <td>
                  {{ canceled.state }} <span>第 {{ canceled.line }} 行</span>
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
