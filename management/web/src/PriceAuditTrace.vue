<script setup lang="ts">
import { computed, ref } from 'vue'
import { timestamp } from './format'
import { useRead } from './useRead'

const props = defineProps<{ requestId: string; target: string }>()
const emit = defineEmits<{ link: [requestId: string] }>()
const states = { pending: '待复核', approved: '已通过', rejected: '已驳回', stale: '已被替代' }
interface Price {
  id: string
  contract: string
  day: string
  draft: number
  base: number
  settlement: string
  prevclose: string
  prevsettle: string
  state: keyof typeof states
  applicant: string
  reason: string
  submittedAt: string
  reviewer: string
  note: string
  reviewedAt: string | null
  applyRequest: string
  reviewRequest: string
  replacedBy: string
  publishedVersion: number | null
  currentVersion: number | null
  current: string | null
}
const page = ref(1)
const size = 5
const url = computed(
  () =>
    '/api/audit/price?' +
    new URLSearchParams({
      requestId: props.requestId,
      target: props.target,
      page: String(page.value),
      size: String(size),
    }),
)
const { data, error, refresh } = useRead<{ total: number; items: Price[] }>(url)
</script>

<template>
  <section aria-label="结算价追踪">
    <h3>结算价追踪 <el-button link @click="refresh">刷新</el-button></h3>
    <p v-if="error" class="warn">{{ error }}</p>
    <p v-else-if="!data">正在核对价格版本…</p>
    <p v-else-if="!data.total">未找到关联申请，历史记录可能缺少请求编号。</p>
    <template v-else>
      <p class="muted">共 {{ data.total }} 条。当前发布价仅供对照，实际结算用价请核对结算批次。</p>
      <article v-for="item in data.items" :key="item.id">
        <strong>{{ item.contract }} · {{ item.day }} · #{{ item.id }}</strong
        >　{{ states[item.state] }}
        <p>
          草稿 v{{ item.draft }}（{{ item.base ? '基于 v' + item.base : '首次提交' }}）　昨收
          {{ item.prevclose }}　昨结 {{ item.prevsettle }}
        </p>
        <p>
          申请结算价 <b>{{ item.settlement }}</b> ·
          {{
            item.publishedVersion
              ? '当时发布 v' + item.publishedVersion
              : item.state === 'approved'
                ? '发布版本未知'
                : '未发布'
          }}
        </p>
        <p>
          当前发布价 {{ item.current ?? '暂无' }}
          {{ item.currentVersion ? '· v' + item.currentVersion : '' }}
        </p>
        <p>
          申请 · {{ item.applicant }} · {{ timestamp(item.submittedAt) }}（北京）<br />{{ item.reason }}
        </p>
        <p v-if="item.reviewedAt">
          {{ item.state === 'stale' ? '替代' : '复核 · ' + item.reviewer }} ·
          {{ timestamp(item.reviewedAt) }}（北京）<br />{{ item.note }}
        </p>
        <span v-if="!item.applyRequest" class="muted">无历史申请编号</span>
        <el-button
          v-else-if="item.applyRequest !== requestId"
          link
          type="primary"
          @click="emit('link', item.applyRequest)"
          >查看申请记录</el-button
        >
        <el-button
          v-if="item.reviewRequest && item.reviewRequest !== requestId"
          link
          type="primary"
          @click="emit('link', item.reviewRequest)"
          >查看复核记录</el-button
        >
        <el-button v-if="item.replacedBy" link type="primary" @click="emit('link', item.replacedBy)"
          >查看替代申请</el-button
        >
      </article>
      <el-pagination
        v-if="data.total > size"
        v-model:current-page="page"
        :page-size="size"
        :total="data.total"
        layout="prev,pager,next"
      />
    </template>
  </section>
</template>
<style scoped>
article {
  border-top: 1px solid var(--el-border-color-light);
  padding: 12px 0;
  overflow-wrap: anywhere;
  font-variant-numeric: tabular-nums;
}
article p {
  margin: 6px 0;
  line-height: 1.55;
}
</style>
