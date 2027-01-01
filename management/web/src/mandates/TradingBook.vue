<script setup lang="ts">
import { computed } from 'vue'
import { useRead } from '../useRead'
import { when } from './model'
const props = defineProps<{ account: string; day: string }>()
defineEmits<{ close: [] }>()
const fields = {
  managed: '管理端可用扣除分配',
  base: '模拟账簿基准',
  held: '挂单冻结',
  margin: '成交保证金',
  fee: '成交手续费',
  remaining: '本户剩余',
  family: '主子合计剩余',
}
type Row = {
  currency: string
  master: string
  at: string
  basis: string
  warning?: string
  pending?: number
} & Partial<Record<keyof typeof fields, string>>
const path = computed(
  () => '/api/mandates/trading-book?' + new URLSearchParams({ account: props.account, day: props.day }),
)
const { data, error, refresh } = useRead<{ rows: Row[] }>(path, false, 10000)
function amount(value?: string) {
  if (value == null) return '—'
  const [whole, frac] = value.split('.')
  return whole.replace(/\B(?=(\d{3})+(?!\d))/g, ',') + (frac ? '.' + frac : '')
}
</script>
<template>
  <el-dialog :model-value="true" title="模拟资金核对" width="min(860px,96vw)" @close="$emit('close')">
    <p>交易账户 {{ account }} · {{ day }} · 仅限当前实例离线模拟</p>
    <el-alert v-if="error" type="error" :title="error" :closable="false" />
    <p v-else-if="!data" role="status">读取中…</p>
    <p v-else-if="!data.rows.length" role="status">当前实例暂无该账户的模拟账簿</p>
    <section v-for="r in data?.rows" :key="r.currency">
      <strong>{{ r.currency }} · 主账户 {{ r.master }}</strong>
      <p>核心快照 {{ when(r.at) }}（北京时间） · {{ r.basis }}</p>
      <el-alert v-if="r.warning" type="warning" :title="r.warning" :closable="false" />
      <p v-if="r.pending">{{ r.pending }} 笔撤单待确认，挂单仍占用额度</p>
      <dl>
        <div v-for="(label, key) in fields" :key="key">
          <dt>{{ label }}</dt>
          <dd>{{ amount(r[key]) }}</dd>
        </div>
      </dl>
    </section>
    <p>管理端资金按查询时读取。刷新只查看最近回执，不会同步划拨。缺少核对依据时显示“—”。</p>
    <template #footer
      ><el-button @click="$emit('close')">关闭</el-button
      ><el-button type="primary" @click="refresh">刷新快照</el-button></template
    >
  </el-dialog>
</template>
<style scoped>
section {
  border-top: 1px solid var(--el-border-color);
  padding-top: 12px;
}
dl {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(min(100%, 310px), 1fr));
  gap: 1px 18px;
}
dl div {
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: 6px;
  padding: 9px;
  background: var(--el-fill-color-light);
}
dd {
  font-variant-numeric: tabular-nums;
  color: var(--el-text-color-primary);
  font-weight: 600;
  margin: 0 0 0 auto;
  overflow-wrap: anywhere;
}
p {
  line-height: 1.6;
}
</style>
