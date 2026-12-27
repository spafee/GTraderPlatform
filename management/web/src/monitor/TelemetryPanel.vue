<script setup lang="ts">
import { ref } from 'vue'
import { useLiveRefresh } from '../live'
import { useRead } from '../useRead'
import { timestamp } from '../format'

interface Runtime {
  run?: string
  configured: boolean
  stale?: boolean
  at?: string
  sourceAt?: string
  data?: {
    day: string
    generation: string
    partition: string
    sequence: string
    state: 'running' | 'closed' | 'aborted'
    orders: string
    reports: string
    fills: string
    dropped: string
    queue_depth: string
    queue_capacity: string
    failures: string
    warnings: string
    orders_per_second?: string
    monitor: Record<string, string | boolean> | null
    a_b_ns: Record<string, string> | null
    a_c_ns: Record<string, string> | null
    b_c_ns: Record<string, string> | null
    a_d_ns: Record<string, string> | null
  }
}
const stages = { a_b_ns: 'A → B', b_c_ns: 'B → C', a_c_ns: 'A → C', a_d_ns: 'A → D' }
const fields = {
  active_slots: '已用订单槽',
  free_slots: '空闲订单槽',
  live_segments: '保留段',
  pending_business: '待处理业务',
  published_rows: '已发布行',
  confirmed_rows: '主写确认行',
  backlog: '主写积压行',
  failed_writers: '失败写入器',
  planned_bytes: '计划字节',
  free_bytes: '可用字节',
}
const alarm: Record<string, string> = {
  healthy: '正常',
  lagging: '积压',
  failed: '异常',
  isolated: '隔离',
  exhausted: '容量耗尽',
  protecting: '保护中',
}
const { data, error, refresh } = useRead<Runtime>(ref('/api/monitor/runtime'), true)
useLiveRefresh(refresh)
</script>
<template>
  <section class="panel telemetry">
    <header class="phead">
      <strong>交易侧运行快照 · 离线 v2</strong>
      <button class="link" @click="refresh">刷新观测</button>
    </header>
    <p class="warn" role="alert" v-if="error">{{ error }}</p>
    <p class="muted" v-else-if="!data?.configured">
      {{ data ? '未配置独立运行目录。订单池、处理延迟和主写积压暂无来源。' : '正在读取观测…' }}
    </p>
    <p class="warn" v-else-if="!data.data">
      批次 {{ data.run }} 尚无有效快照，请核查观测目录和后台任务。
    </p>
    <template v-else>
      <p v-if="data.stale" class="warn">观测过期或与原序号不一致，仅显示上次保留的历史快照。</p>
      <p>
        {{ data.run }} · {{ data.data.day }} · 分区 {{ data.data.partition }} · 代际
        {{ data.data.generation }} · 观测序号 {{ data.data.sequence }} ·
        {{ { running: '运行中', closed: '已结束', aborted: '中断' }[data.data.state] }}
      </p>
      <p>
        接收委托 {{ data.data.orders }}　回报 {{ data.data.reports }}　成交 {{ data.data.fills }}　队列
        {{ data.data.queue_depth }} / {{ data.data.queue_capacity }}　丢弃 {{ data.data.dropped }}　异常
        {{ data.data.failures }}　警告 {{ data.data.warnings }}
      </p>
      <template v-if="data.data.monitor">
        <p>
          任期 {{ data.data.monitor.term }} · {{ alarm[String(data.data.monitor.alarm)] }}　{{
            data.data.monitor.isolated ? '已隔离' : '未隔离'
          }}　{{ data.data.monitor.protecting ? '保护中' : '未触发保护' }}
        </p>
        <dl>
          <div v-for="(label, key) in fields" :key="key">
            <dt>{{ label }}</dt>
            <dd>{{ data.data.monitor[key] }}</dd>
          </div>
        </dl>
      </template>
      <p class="warn" v-else>缺少控制采样，无法判断订单池状态。</p>
      <div class="scroll">
        <table aria-label="交易处理延迟">
          <thead>
            <tr>
              <th>延迟区间 · ns</th>
              <th>P50</th>
              <th>P99</th>
              <th>P99.9</th>
              <th>最大</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="(label, key) in stages" :key="key">
              <td>{{ label }}</td>
              <td v-for="n in ['p50', 'p99', 'p999', 'max']" :key="n">
                {{ data.data[key]?.[n] ?? '不可用' }}
              </td>
            </tr>
          </tbody>
        </table>
      </div>
      <p class="muted">
        源文件 {{ timestamp(data.sourceAt!) }} · 采样
        {{ timestamp(data.at!) }} 北京时间。主写确认仅覆盖本地归档。观测序号不能用作结算截止。
      </p>
    </template>
  </section>
</template>
<style scoped>
.telemetry {
  font-size: 13px;
  font-variant-numeric: tabular-nums;
}
p {
  margin: 0 0 12px;
  padding: 0 var(--pad);
  line-height: 1.65;
  overflow-wrap: anywhere;
}
dl {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(122px, 1fr));
  gap: 1px;
  background: var(--line);
  margin: 0;
}
dl div {
  padding: 12px var(--pad);
  background: var(--soft);
}
dt {
  font-size: 12px;
  color: var(--muted);
}
dd {
  margin: 6px 0 0;
  font-weight: 600;
  overflow-wrap: anywhere;
}
table {
  width: 100%;
  text-align: right;
  border-collapse: collapse;
  margin-bottom: 10px;
  white-space: nowrap;
}
th,
td {
  height: 37px;
  padding: 0 var(--pad);
  border-top: 1px solid var(--line);
}
th:first-child,
td:first-child {
  text-align: left;
}
</style>
