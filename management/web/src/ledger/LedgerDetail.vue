<script setup lang="ts">
import { computed } from 'vue'
import { timestamp } from '../format'
import { format, kinds, events, type Row } from './model'
const props = defineProps<{ row: Row }>()
defineEmits<{ close: []; trace: [id: string] }>()
const amounts = computed(() => {
  const r = props.row
  return [
    ['现金余额', r.balanceBefore, r.balanceAfter],
    ['账户权益', r.equityBefore, r.equityAfter],
    ['资金申请冻结', r.heldBefore, r.heldAfter],
    ['可用资金', r.availableBefore, r.availableAfter],
  ] as const
})
</script>
<template>
  <el-dialog
    :model-value="true"
    :title="'流水 #' + row.id + ' · ' + kinds[row.kind] + ' / ' + events[row.event]"
    width="min(590px,94vw)"
    @close="$emit('close')"
  >
    <dl>
      <dt>账户</dt>
      <dd>{{ row.account }} · {{ row.currency }}</dd>
      <template v-if="row.peer"
        ><dt>对方</dt>
        <dd>{{ row.peer }} · {{ row.peerCurrency }}</dd></template
      >
      <dt>交易日</dt>
      <dd>{{ row.day }}</dd>
      <dt>记录时间（北京）</dt>
      <dd>{{ timestamp(row.at) }}</dd>
      <dt>业务编号</dt>
      <dd>{{ row.clientId }}</dd>
      <dt>关联申请</dt>
      <dd>
        <button class="link" @click="$emit('trace', row.request)">
          #{{ row.request }} · 全部关联流水
        </button>
      </dd>
      <template v-if="row.original"
        ><dt>被冲正申请</dt>
        <dd>
          <button class="link" @click="$emit('trace', row.original)">#{{ row.original }}</button>
        </dd></template
      >
      <dt>申请人 / 经办人</dt>
      <dd>{{ row.applicant }} / {{ row.actor }}</dd>
      <dt>申请原因</dt>
      <dd>{{ row.reason }}</dd>
    </dl>
    <div class="scroll">
      <table>
        <thead>
          <tr>
            <th>{{ row.currency }}</th>
            <th>变动前</th>
            <th>变动后</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="[name, before, after] in amounts" :key="name">
            <td>{{ name }}</td>
            <td>{{ format(before) }}</td>
            <td>{{ format(after) }}</td>
          </tr>
        </tbody>
      </table>
    </div>
    <p>
      本笔收付 {{ format(row.delta, true) }}　冻结变化 {{ format(row.heldDelta, true) }}　费用变化
      {{ format(row.feeDelta, true) }}
    </p>
    <template #footer><el-button @click="$emit('close')">关闭</el-button></template>
  </el-dialog>
</template>
<style scoped>
dl {
  display: grid;
  grid-template-columns: auto minmax(0, 1fr);
  gap: 10px;
  margin: 0 0 16px;
}
dt {
  color: var(--muted);
}
dd {
  margin: 0;
  text-align: right;
  overflow-wrap: anywhere;
}
table {
  border-collapse: collapse;
  width: 100%;
  font-variant-numeric: tabular-nums;
}
td,
th {
  text-align: right;
  border-bottom: 1px solid var(--line);
  padding: 8px;
  white-space: nowrap;
}
th {
  text-align: right;
  font-weight: 500;
  background: var(--soft);
}
td:first-child,
th:first-child {
  text-align: left;
}
p {
  margin: 14px 0 0;
  font-size: 13px;
  line-height: 1.75;
}
</style>
