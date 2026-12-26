<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { useRead } from './useRead'
import type { AuditEvent } from './types'
import { timestamp } from './format'
defineProps<{ admin: boolean; page: string }>()
const value = shallowRef(''),
  query = shallowRef(''),
  current = shallowRef(1),
  detail = shallowRef<AuditEvent>()
const { data, error, refresh } = useRead<{ items: AuditEvent[]; total: number }>(
  computed(() => '/api/audit?page=' + current.value + '&size=20&q=' + encodeURIComponent(query.value)),
)
function find() {
  current.value = 1
  query.value = value.value.trim()
  refresh()
}
const titles: Record<string, string> = {
  id: '账户编号',
  name: '名称',
  status: '交易权限',
  version: '版本',
  marginRate: '保证金率 (%)',
  openRate: '开仓费率 (%)',
  closeRate: '平昨费率 (%)',
  todayRate: '平今费率 (%)',
  group: '账户组',
}
function display(val: unknown) {
  return val == null ? '—' : typeof val === 'object' ? JSON.stringify(val, null, 2) : String(val)
}
const changes = computed(() =>
  Array.from(
    new Set([...Object.keys(detail.value?.before ?? {}), ...Object.keys(detail.value?.after ?? {})]),
  ),
)
</script>
<template>
  <section class="panel">
    <form class="phead toolbar" role="search" @submit.prevent="find">
      <el-input
        style="max-width: 310px; flex: 1"
        v-model="value"
        name="log-search"
        aria-label="搜索操作日志"
        clearable
        maxlength="80"
        autocomplete="off"
        placeholder="操作人、动作或对象…"
        @clear="find"
      />
      <el-button native-type="submit" type="primary">查询</el-button>
    </form>
    <p v-if="error" role="alert" class="loading">
      {{ error }} <button class="link" @click="refresh">重试</button>
    </p>
    <p v-else-if="!data" class="loading" role="status">正在读取操作日志…</p>
    <template v-else>
      <div class="scroll">
        <table class="audit">
          <thead>
            <tr>
              <th>时间（北京）</th>
              <th>操作人</th>
              <th>动作</th>
              <th>对象</th>
              <th>操作原因</th>
              <th>记录</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="r in data.items" :key="r.id">
              <td class="num">{{ timestamp(r.at) }}</td>
              <td>{{ r.username }}</td>
              <td>{{ r.action }}</td>
              <td>{{ r.target }}</td>
              <td>{{ r.reason || '—' }}</td>
              <td><button class="link" @click="detail = r">查看详情</button></td>
            </tr>
          </tbody>
        </table>
      </div>
      <p v-if="!data.total" class="loading">未找到操作记录</p>
      <div class="pager">
        <span>共 {{ data.total }} 条</span
        ><el-pagination
          small
          v-model:current-page="current"
          :page-size="20"
          :pager-count="5"
          layout="prev,pager,next"
          :total="data.total"
        />
      </div>
    </template>
  </section>
  <el-dialog
    v-if="detail"
    :model-value="true"
    width="min(620px,94vw)"
    title="操作记录"
    @close="detail = undefined"
  >
    <p>{{ timestamp(detail.at) }}　{{ detail.username }}　{{ detail.action }}　{{ detail.target }}</p>
    <p>原因　{{ detail.reason || '—' }}</p>
    <table v-if="changes.length" class="diff">
      <thead>
        <tr>
          <th>字段</th>
          <th>操作前</th>
          <th>操作后</th>
        </tr>
      </thead>
      <tbody>
        <tr v-for="k in changes" :key="k">
          <td>{{ titles[k] || k }}</td>
          <td>{{ display(detail.before?.[k]) }}</td>
          <td>{{ display(detail.after?.[k]) }}</td>
        </tr>
      </tbody>
    </table>
  </el-dialog>
</template>
<style scoped>
form.phead {
  justify-content: flex-start;
}
table {
  border-collapse: collapse;
  width: 100%;
  text-align: left;
  font-size: 13px;
}
.audit {
  min-width: 760px;
}
th,
td {
  padding: 6px 14px;
  border-bottom: 1px solid var(--line);
  height: 37px;
}
th {
  color: var(--muted);
  background: var(--soft);
  font-weight: 500;
}
.audit :is(th, td):not(:nth-child(5)) {
  white-space: nowrap;
}
td,
p {
  overflow-wrap: anywhere;
}
p {
  margin-bottom: 14px;
}
.diff {
  table-layout: fixed;
  white-space: pre-wrap;
}
</style>
