<script setup lang="ts">
import { ref, computed } from 'vue'
import { useSession } from './session'
import { useLiveRefresh } from './live'
import { useRead } from './useRead'
import type { Monitor } from './monitor/model'
import { ReceiptText, Clock3, Inbox, ClipboardList, ChartNoAxesCombined, Activity } from '@lucide/vue'
const session = useSession()
const { data, error, refresh } = useRead<{ todo: number; mine: number; history: number }>(
  ref('/api/approvals?size=1'),
  true,
)
const monitor = useRead<Monitor>(
  computed(() => (session.can('monitor.read') ? '/api/monitor?size=1' : '')),
  true,
)
useLiveRefresh(() => {
  refresh()
  if (session.can('monitor.read')) monitor.refresh()
})
const alerts = computed(() => monitor.data.value?.snapshot.alerts.length)
const heartbeat = computed(() =>
  monitor.data.value?.snapshot.rows.find((row) => row.name === '采样心跳'),
)
const receipt = computed(() =>
  monitor.data.value?.snapshot.rows.find((row) => row.name === '结算消费者'),
)
const receipts = { ok: '已确认', warning: '待确认', critical: '冻结', missing: '不可用', info: '待查证' }
</script>
<template>
  <nav class="panel shortcuts" aria-label="运营概况">
    <RouterLink to="/approvals?view=todo"
      ><Inbox :size="16" />我的待办
      <b :class="{ warn: data?.todo }">{{ data?.todo ?? '—' }}</b></RouterLink
    >
    <RouterLink to="/approvals?view=mine"
      ><ClipboardList :size="16" />我的申请 <b>{{ data?.mine ?? '—' }}</b></RouterLink
    >
    <RouterLink v-if="session.can('report.read')" to="/reports"
      ><ChartNoAxesCombined :size="16" />报表分析</RouterLink
    >
    <template v-if="session.can('monitor.read')">
      <RouterLink to="/monitor" :title="heartbeat?.value">
        <Clock3 :size="16" />采样心跳
        <b :class="{ warn: heartbeat?.status === 'critical' }">
          {{
            !heartbeat
              ? '—'
              : heartbeat.status === 'ok'
                ? '正常'
                : heartbeat.status === 'critical'
                  ? '异常'
                  : '待采样'
          }}
        </b>
      </RouterLink>
      <RouterLink to="/monitor"
        ><Activity :size="16" />运行告警
        <b :class="{ warn: alerts }">{{ alerts ?? '—' }}</b>
      </RouterLink>
      <RouterLink to="/platform" :title="receipt?.source">
        <ReceiptText :size="16" />SIMX 回执
        <b :class="{ warn: receipt?.status === 'critical' || receipt?.status === 'warning' }">
          {{ receipt ? receipts[receipt.status] : '—' }}
        </b>
      </RouterLink>
    </template>
    <button v-if="error" class="link" @click="refresh">重新获取待办</button>
  </nav>
</template>
<style scoped>
.shortcuts {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(150px, 1fr));
  padding: 6px 0;
  font-size: 13px;
}
a {
  display: flex;
  gap: 8px;
  align-items: center;
  justify-content: center;
  min-height: 34px;
  color: var(--text);
}
a:hover {
  color: var(--accent);
  background: var(--soft);
}
a + a {
  border-left: 1px solid var(--line);
}
svg {
  color: var(--accent);
}
</style>
