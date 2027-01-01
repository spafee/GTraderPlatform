<script setup lang="ts">
import { timestamp } from '../format'
import { amount, kinds, fundState, type FundRequest } from './model'
defineProps<{ item: FundRequest; hold?: string; preview?: boolean }>()
</script>
<template>
  <dl class="facts">
    <template v-if="!preview">
      <dt>申请编号</dt>
      <dd>#{{ item.id }} · {{ fundState(item) }}</dd>
    </template>
    <template v-if="item.twoStage">
      <dt>审批流程</dt>
      <dd>经办、初审、终审由三人分别办理。初审通过后保留冻结，终审通过后过账。</dd>
      <template v-if="item.firstReviewer">
        <dt>初审人</dt>
        <dd>{{ item.firstReviewer }} · {{ item.firstAt ? timestamp(item.firstAt) : '时间未知' }}</dd>
        <dt>初审意见</dt>
        <dd>{{ item.firstNote }}</dd>
      </template>
    </template>
    <dt>交易日</dt>
    <dd>{{ item.day }}</dd>
    <dt>业务类型</dt>
    <dd>{{ kinds[item.kind] }}</dd>
    <template v-if="item.originalId"
      ><dt>原申请编号</dt>
      <dd>#{{ item.originalId }}</dd></template
    >
    <dt>{{ item.peer ? '转出账户' : '账户编号' }}</dt>
    <dd>{{ item.account }}</dd>
    <dt>{{ item.peer ? '转出金额' : '业务金额' }}</dt>
    <dd>{{ amount(item.amount) }} {{ item.currency }}</dd>
    <template v-if="item.peer">
      <dt>转入账户</dt>
      <dd>{{ item.peer }}</dd>
      <dt>转入金额</dt>
      <dd>{{ amount(item.peerAmount) }} {{ item.peerCurrency }}</dd>
    </template>
    <template v-if="item.fxRate">
      <dt>结算汇率</dt>
      <dd>{{ item.fxRate }} · v{{ item.fxVersion }}</dd>
    </template>
    <template v-if="hold !== undefined">
      <dt>提交后冻结</dt>
      <dd class="warn">{{ amount(hold) }} {{ item.currency }}</dd>
    </template>
    <dt>申请原因</dt>
    <dd>{{ item.reason }}</dd>
    <template v-if="!preview">
      <dt>申请人</dt>
      <dd>{{ item.applicant }} · {{ timestamp(item.submittedAt) }}</dd>
      <template v-if="item.reviewer">
        <dt>{{ item.twoStage ? (item.firstReviewer ? '终审人' : '初审人') : '复核人' }}</dt>
        <dd>{{ item.reviewer }} · {{ timestamp(item.reviewedAt) }}</dd>
        <dt>复核意见</dt>
        <dd>{{ item.reviewNote }}</dd>
      </template>
      <dt>申请标识</dt>
      <dd>{{ item.clientId }}</dd>
    </template>
  </dl>
</template>
<style scoped>
.facts {
  display: grid;
  grid-template-columns: auto minmax(0, 1fr);
  gap: 10px 14px;
  margin: 4px 0 14px;
  font-variant-numeric: tabular-nums;
}
dt {
  color: var(--muted);
}
dd {
  margin: 0;
  text-align: right;
  overflow-wrap: anywhere;
  color: var(--ink);
}
</style>
