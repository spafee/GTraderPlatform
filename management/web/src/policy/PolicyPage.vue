<script setup lang="ts">
import BusinessRows from '../BusinessRows.vue'
import { computed, shallowRef, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import { RefreshCw, FilePlus2 } from '@lucide/vue'
import { useRead } from '../useRead'
import { useSession } from '../session'
import { request, errorText } from '../api'
import { timestamp } from '../format'
import {
  changes,
  domains,
  domainOf,
  effects,
  type Policy,
  type Domain,
  type Version,
  type Task,
} from './model'
import PolicyDialog from './PolicyDialog.vue'

defineProps<{ admin: boolean; page: string }>()
const route = useRoute(),
  router = useRouter(),
  session = useSession()
const domain = computed(() => domainOf(route.query.domain))
const local = computed(() => domain.value === 'management')
const focus = computed(() =>
  typeof route.query.id === 'string' && /^[1-9]\d*$/.test(route.query.id) ? route.query.id : '',
)
const pageNo = shallowRef(1)
const issue = shallowRef('')
const downloading = shallowRef(false)
const task = shallowRef<Task>()
const compare = shallowRef('')
const writable = computed(() => session.can('system.write'))
const url = computed(
  () =>
    '/api/policy?' +
    new URLSearchParams({
      domain: domain.value,
      page: String(pageNo.value),
      size: '10',
      id: focus.value || '0',
    }),
)
const { data, error, refresh } = useRead<Policy>(url)
const compared = computed(() => data.value?.items.find((i) => i.id === compare.value))
const other = computed(() => compared.value?.config ?? data.value?.defaults)
const canPublish = computed(() => data.value && writable.value && !data.value.pending)
function choose(value: Domain) {
  router.replace({ path: '/policy', query: { domain: value } })
}
function canReview(item: Version) {
  return item.state === 'pending' && item.proposer !== session.user?.username && session.can('review')
}
watch([domain, focus], () => {
  task.value = undefined
  pageNo.value = 1
  issue.value = ''
})
watch(url, () => {
  compare.value = ''
})
function close(saved: boolean) {
  task.value = undefined
  if (saved) {
    pageNo.value = 1
    if (focus.value) choose(domain.value)
  }
  refresh()
}
async function download(item: Version) {
  if (downloading.value) return
  downloading.value = true
  issue.value = ''
  try {
    const reply = await request('/api/policy/versions/' + item.id + '/export')
    const link = document.createElement('a')
    link.href = URL.createObjectURL(await reply.blob())
    link.download = 'offline-' + item.domain + '-v' + item.version + '.json'
    link.click()
    window.setTimeout(() => URL.revokeObjectURL(link.href), 5000)
  } catch (e) {
    issue.value = errorText(e)
  } finally {
    downloading.value = false
  }
}
</script>
<template>
  <div class="stack policy">
    <section class="panel">
      <div class="phead">
        <nav class="toolbar" aria-label="参数类别">
          <button
            v-for="(title, key) in domains"
            :key="key"
            class="tab"
            :aria-pressed="domain === key"
            @click="choose(key)"
          >
            {{ title }}
          </button>
        </nav>
        <div class="toolbar">
          <el-button :icon="RefreshCw" aria-label="刷新参数版本" @click="refresh" />
          <el-button
            v-if="writable"
            :disabled="!canPublish"
            :icon="FilePlus2"
            type="primary"
            @click="task = { kind: 'publish' }"
            >新建版本</el-button
          >
        </div>
      </div>
      <template v-if="data && other">
        <div class="summary">
          <div>
            <h2>
              {{ local ? '监控生效配置' : '离线参数方案' }} ·
              {{ data.version ? 'v' + data.version : local ? '程序默认' : '未审批模板' }}
            </h2>
            <p :class="local ? 'muted' : 'hold'">
              {{
                local
                  ? '独立复核后应用于运行监控。保留策略仅清理监控采样和已结束告警。'
                  : '复核后仅可导出离线 JSON。缺少交易平台回执，未下发、未生效。'
              }}
            </p>
            <p v-if="data.pending" class="hold">已有待复核版本，请先处理当前申请。</p>
          </div>
          <router-link v-if="local" to="/monitor" class="link">查看运行监控</router-link>
          <router-link
            v-if="domain === 'risk' && session.can('reference.read')"
            to="/parameters"
            class="link"
            >查看市场草稿</router-link
          >
        </div>
        <div class="phead">
          <h2>版本对比</h2>
          <label
            >对比版本　
            <select v-model="compare">
              <option value="">{{ local ? '程序默认' : '初始模板' }}</option>
              <option v-for="item in data.items" :key="item.id" :value="item.id">
                v{{ item.version }} · {{ effects[item.effect] }}
              </option>
            </select>
          </label>
        </div>
        <div class="scroll">
          <table aria-label="版本对比">
            <thead>
              <tr>
                <th>参数</th>
                <th>{{ local ? '生效值' : '方案值' }}</th>
                <th>{{ compared ? 'v' + compared.version : local ? '程序默认' : '模板值' }}</th>
                <th>差异</th>
                <th>单位</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="f in data.fields" :key="f.key">
                <td>{{ f.label }}</td>
                <td class="code">{{ data.current[f.key] }}</td>
                <td>{{ other[f.key] }}</td>
                <td :class="data.current[f.key] !== other[f.key] ? 'accent' : 'muted'">
                  {{ data.current[f.key] !== other[f.key] ? '不同' : '一致' }}
                </td>
                <td>{{ f.unit || '—' }}</td>
              </tr>
            </tbody>
          </table>
        </div>
        <div
          v-if="
            canPublish &&
            local &&
            data.version &&
            changes(data.fields, data.current, data.defaults).length
          "
          class="phead"
        >
          <button class="link" @click="task = { kind: 'rollback', source: 0, config: data.defaults }">
            申请恢复程序默认值
          </button>
        </div>
      </template>
      <div v-else role="status" class="empty">{{ error || '正在读取版本…' }}</div>
    </section>
    <section class="panel" v-if="data">
      <div class="phead">
        <h2>发布与回退记录</h2>
        <button v-if="focus" class="link" @click="choose(domain)">查看全部版本</button>
        <span v-else class="muted">显示北京时间</span>
      </div>
      <div class="scroll">
        <table aria-label="参数版本记录">
          <thead>
            <tr>
              <th>版本</th>
              <th>操作</th>
              <th>状态</th>
              <th>申请人</th>
              <th>申请时间</th>
              <th>复核人</th>
              <th>变更项</th>
              <th class="last">操作</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="i in data.items" :key="i.id">
              <td>v{{ i.version }}</td>
              <td>
                {{ i.action === 'rollback' ? (i.source ? '回退至 v' + i.source : '恢复默认') : '发布' }}
              </td>
              <td
                :class="
                  i.effect === 'active'
                    ? 'ok'
                    : i.effect === 'pending' || i.effect === 'offline'
                      ? 'hold'
                      : 'muted'
                "
              >
                {{ effects[i.effect] }}
              </td>
              <td>{{ i.proposer }}</td>
              <td>{{ timestamp(i.proposedAt) }}</td>
              <td>{{ i.reviewer || '—' }}</td>
              <td>{{ changes(data.fields, i.before, i.config).length }}</td>
              <td class="last">
                <button class="link" @click="task = { kind: 'detail', item: i }">
                  {{ canReview(i) ? '复核' : '详情' }}
                </button>
                <button
                  v-if="writable && i.state === 'approved'"
                  class="link"
                  :disabled="downloading"
                  @click="download(i)"
                >
                  导出
                </button>
                <button
                  v-if="
                    canPublish &&
                    i.effect === 'archived' &&
                    changes(data.fields, i.config, data.current).length
                  "
                  class="link"
                  @click="task = { kind: 'rollback', source: i.version, config: i.config }"
                >
                  回退
                </button>
              </td>
            </tr>
          </tbody>
        </table>
      </div>
      <div v-if="!data.items.length" class="empty">{{ focus ? '找不到对应版本' : '暂无版本申请' }}</div>
      <p v-if="issue" role="alert" class="hold">{{ issue }}</p>
      <div v-if="data.total > 10" class="pager">
        <span>共 {{ data.total }} 个版本</span>
        <el-pagination
          v-model:current-page="pageNo"
          layout="prev,pager,next"
          :total="data.total"
          :page-size="10"
          :pager-count="5"
          size="small"
        />
      </div>
    </section>
    <PolicyDialog v-if="task && data" :task="task" :data="data" @close="close" />

    <BusinessRows page="policy" />
  </div>
</template>
<style scoped>
@import '../operations/table.css';
.policy {
  color: var(--text);
  font-size: 13px;
  overflow-wrap: anywhere;
}
.phead {
  padding-block: 12px;
}
.tab {
  padding: 6px 10px;
  border-radius: 6px;
}
.tab[aria-pressed='true'] {
  color: var(--accent);
  background: var(--hi);
  font-weight: 600;
}
.summary {
  margin: 4px var(--pad);
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 10px;
  flex-wrap: wrap;
  background: var(--soft);
  border-radius: 8px;
  padding: 12px 16px;
}
.summary p {
  margin-top: 5px;
}
.hold {
  color: #925114;
}
.ok {
  color: #087762;
}
.accent {
  color: var(--accent);
}
select {
  border: 1px solid #d9e1ec;
  padding: 5px 8px;
  border-radius: 6px;
  height: 32px;
  background: var(--paper);
}
.last {
  position: sticky;
  right: 0;
  border-left: 1px solid var(--line);
}
td.last {
  background: var(--paper);
}
.link + .link {
  margin-left: 12px;
}
</style>
