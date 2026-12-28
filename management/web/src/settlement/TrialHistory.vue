<script setup lang="ts">
import { computed, ref, shallowRef, watch } from 'vue'
import { RefreshCw } from '@lucide/vue'
import { useRead } from '../useRead'
import { useSession } from '../session'
import { timestamp } from '../format'
import {
  kinds,
  states,
  rangeName,
  show,
  sameRange,
  type Batch,
  type History,
  type Options,
  type Scope,
} from './trial'
import TrialRange from './TrialRange.vue'

const props = defineProps<{ options?: Options; revision: number }>()
defineEmits<{ view: [batch: Batch, compareId?: string] }>()
const session = useSession()
const empty = () => ({ day: '', scope: '' as Scope | '', target: '', state: '', kind: '' })
const filters = ref(empty())
const page = shallowRef(1)
const previous = shallowRef<Batch>()
const url = computed(() => {
  const params = new URLSearchParams({ page: String(page.value), size: '20' })
  for (const [key, value] of Object.entries(filters.value)) if (value) params.set(key, value)
  return '/api/settlements?' + params
})
const { data, error, refresh } = useRead<History>(url)
watch(
  filters,
  () => {
    page.value = 1
  },
  { deep: true, flush: 'sync' },
)
function reset() {
  previous.value = undefined
  filters.value = empty()
}
watch(
  () => props.revision,
  () => {
    reset()
    refresh()
  },
)
function pin(batch: Batch) {
  previous.value = batch
  filters.value = { ...empty(), day: batch.day, scope: batch.scope, target: batch.target }
}
</script>
<template>
  <section class="panel">
    <div class="phead">
      <h2>试算历史与复核</h2>
      <span class="grow" />
      <button class="icon" aria-label="刷新试算历史" @click="refresh"><RefreshCw :size="16" /></button>
    </div>
    <div class="bar filter">
      <TrialRange
        v-if="options"
        :options="options"
        history
        v-model:day="filters.day"
        v-model:scope="filters.scope"
        v-model:target="filters.target"
      />
      <select class="entry" aria-label="试算类型" v-model="filters.kind">
        <option value="">全部类型</option>
        <option v-for="(label, key) in kinds" :key="key" :value="key">{{ label }}</option>
      </select>
      <select class="entry" aria-label="复核进度" v-model="filters.state">
        <option value="">全部进度</option>
        <option v-for="(label, key) in states" :key="key" :value="key">{{ label }}</option>
      </select>
      <button class="link" @click="reset">重置</button>
    </div>
    <div v-if="previous" class="trial-note bar">
      对比基准 #{{ previous.id }} · {{ previous.day }} ·
      {{ rangeName(previous) }}，请在同日同范围的另一批次点“对比”。
      <button class="link" @click="previous = undefined">取消对比</button>
    </div>
    <div class="scroll">
      <table aria-label="试算历史">
        <thead>
          <tr>
            <th>批次</th>
            <th>进度</th>
            <th>交易日</th>
            <th>范围</th>
            <th>操作</th>
            <th>类型</th>
            <th class="numeric">核查事项</th>
            <th class="numeric">试算盈亏 CNY</th>
            <th class="numeric">保证金 CNY</th>
            <th class="numeric">手续费 CNY</th>
            <th>申请人</th>
            <th>申请时间（北京）</th>
            <th>复核人</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="item in data?.items" :key="item.id">
            <td>
              <button class="link" @click="$emit('view', item)">#{{ item.id }}</button>
            </td>
            <td :class="{ warn: item.state === 'pending', negative: item.state === 'rejected' }">
              {{ states[item.state] }}
            </td>
            <td>{{ item.day }}</td>
            <td>{{ rangeName(item) }}</td>
            <td>
              <button class="link" @click="$emit('view', item)">
                {{
                  item.state === 'pending' &&
                  session.can('review') &&
                  session.user?.username !== item.applicant
                    ? '复核'
                    : '查看'
                }}
              </button>
              <button class="link" v-if="!previous" @click="pin(item)">选为基准</button>
              <button
                class="link"
                v-else-if="previous.id !== item.id && sameRange(item, previous)"
                @click="$emit('view', item, previous.id)"
              >
                对比
              </button>
            </td>
            <td>
              {{ kinds[item.kind] }} <span class="muted" v-if="item.baseId">原 #{{ item.baseId }}</span>
            </td>
            <td class="numeric" :class="{ warn: item.summary.issues }">{{ item.summary.issues }}</td>
            <td v-for="key in ['pnl', 'margin', 'fee'] as const" :key="key" class="numeric">
              {{ show(key, item.summary[key]) }}
            </td>
            <td>{{ item.applicant }}</td>
            <td>{{ timestamp(item.submittedAt) }}</td>
            <td>{{ item.reviewer || '—' }}</td>
          </tr>
        </tbody>
      </table>
    </div>
    <p v-if="error" class="negative empty" role="alert">
      {{ error }} <button class="link" @click="refresh">重试</button>
    </p>
    <p v-else-if="!data" class="empty" role="status">正在查询试算历史…</p>
    <p v-else-if="!data.total" class="empty">当前范围尚无试算记录</p>
    <div v-else class="pager">
      <span>共 {{ data.total }} 批 · 可在已批准的最新批次中更正或重算</span>
      <el-pagination
        v-model:current-page="page"
        size="small"
        :pager-count="5"
        :page-size="data.size"
        :total="data.total"
        layout="prev,pager,next"
      />
    </div>
  </section>
</template>
<style scoped>
@import './trial.css';
.filter {
  padding: 0 var(--pad) 12px;
  font-size: 13px;
}
</style>
