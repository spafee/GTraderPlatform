<script setup lang="ts">
import { computed, ref, shallowRef, watch } from 'vue'
import { RefreshCw, Search, SlidersHorizontal } from '@lucide/vue'
import AccountPicker from '../shared/AccountPicker.vue'
import { useRead } from '../useRead'
import type { Directory } from '../accounts/directory'
import { blank, exactFilters, issue, sources, choices, venues, type View } from './model'

const props = defineProps<{ runtime?: boolean; allowRun?: boolean; view: View }>()
const emit = defineEmits<{ apply: [view: View]; refresh: [] }>()
const activeSources = computed(() =>
  props.runtime
    ? { ...(props.allowRun ? { run: sources.run } : {}), platform: '内部账户 · 离线平台' }
    : { simulation: sources.simulation, platform: sources.platform },
)
const draft = ref({ ...props.view.filters })
const run = computed(() => draft.value.source === 'run')
const statusOptions = computed(() => choices(props.view.kind, run.value))
const advanced = computed(() =>
  run.value
    ? {
        market: '市场',
        generation: '交易代',
        cutoff: '截止序号',
        ...(['changes', 'fills'].includes(props.view.kind) ? { correction: '更正编号' } : {}),
        contract: '合约',
        ...(props.view.kind === 'positions'
          ? {}
          : { order: '委托编号', fill: '成交编号', session: '柜台会话' }),
      }
    : exactFilters,
)
const expanded = shallowRef(false)
const warning = shallowRef('')
const groups = useRead<Directory>(computed(() => (run.value ? '' : '/api/account-directory')))
const more = computed(() =>
  Object.entries({
    ...exactFilters,
    session: '柜台会话',
    generation: '交易代',
    cutoff: '截止序号',
    correction: '更正编号',
    from: '起始时间',
    to: '结束时间',
    side: '方向',
  }).filter(([id]) => !!props.view.filters[id as keyof typeof draft.value]),
)
const dirty = computed(() => JSON.stringify(draft.value) !== JSON.stringify(props.view.filters))
const venueOptions = computed(() =>
  Object.entries(venues).filter(([key]) => (key === 'platform') === (draft.value.source === 'platform')),
)
watch(
  () => props.view.filters,
  (f) => {
    draft.value = { ...f }
    warning.value = ''
  },
)
function apply() {
  const next = { kind: props.view.kind, filters: { ...draft.value }, page: 1 }
  warning.value = issue(next)
  if (!warning.value) emit('apply', next)
}
function changeSource() {
  // Only the runtime ledger has an independent account namespace.
  if (props.runtime) {
    draft.value = { ...blank(), day: draft.value.day, source: draft.value.source }
  } else {
    draft.value.venue = ''
  }
  apply()
}
function reset() {
  draft.value = { ...blank(), day: props.view.filters.day, source: props.view.filters.source }
  if (!Object.hasOwn(sources, draft.value.source)) draft.value.source = 'simulation'
  if (!draft.value.day) draft.value.day = blank().day
  apply()
}
function remove(id: string) {
  draft.value[id as keyof typeof draft.value] = ''
  apply()
}
</script>
<template>
  <form class="filters" role="search" @submit.prevent="apply">
    <div class="toolbar">
      <label
        >数据来源<select v-model="draft.source" aria-label="交易来源" @change="changeSource">
          <option v-for="(text, id) in activeSources" :key="id" :value="id">{{ text }}</option>
        </select></label
      >
      <label
        >交易日<input v-model="draft.day" type="date" aria-label="查询交易日" required @change="apply"
      /></label>
      <AccountPicker
        :key="draft.source"
        :runtime="run"
        v-model="draft.account"
        :label="run ? '全部交易账户' : '全部可见账户'"
      />
      <label v-if="run"
        >交易段<input
          v-model.trim="draft.term"
          name="term"
          inputmode="numeric"
          maxlength="20"
          placeholder="全部交易段"
      /></label>
      <el-select
        v-else
        v-model="draft.group"
        aria-label="账户组筛选"
        placeholder="全部账户组"
        filterable
        clearable
        value-on-clear=""
        :no-data-text="groups.error.value || '无可选组'"
      >
        <el-option v-for="g in groups.data.value?.groups" :key="g.name" :value="g.name" />
      </el-select>
      <span class="grow" />
      <button type="button" class="icon" aria-label="刷新交易记录" @click="emit('refresh')">
        <RefreshCw :size="16" />
      </button>
    </div>
    <div class="toolbar">
      <el-input
        v-model="draft.q"
        :prefix-icon="Search"
        clearable
        aria-label="交易关键词"
        :placeholder="run ? '账户、委托、成交、更正或合约编号' : '编号、策略、合约或原因'"
        maxlength="80"
      />
      <select v-if="!run" v-model="draft.venue" aria-label="交易渠道" @change="apply">
        <option value="">全部渠道</option>
        <option v-for="[id, label] in venueOptions" :key="id" :value="id">{{ label }}</option>
      </select>
      <select
        v-if="Object.keys(statusOptions).length > 1"
        v-model="draft.status"
        aria-label="状态筛选"
        @change="apply"
      >
        <option value="">全部状态</option>
        <option v-for="(label, id) in statusOptions" :key="id" :value="id">{{ label }}</option>
      </select>
      <el-button :icon="SlidersHorizontal" :aria-expanded="expanded" @click="expanded = !expanded">{{
        expanded ? '收起筛选' : '更多筛选'
      }}</el-button>
      <el-button type="primary" native-type="submit">查询</el-button>
      <button type="button" class="link" @click="reset">重置</button>
    </div>
    <div v-if="expanded" class="advanced">
      <label v-for="(label, id) in advanced" :key="id"
        >{{ label
        }}<input
          v-model.trim="draft[id]"
          :name="id"
          maxlength="80"
          placeholder="精确匹配"
          autocomplete="off"
      /></label>
      <label v-if="run && ['orders', 'positions', 'fills', 'details'].includes(view.kind)"
        >方向<select v-model="draft.side" name="side">
          <option value="">全部方向</option>
          <option
            v-for="v in view.kind === 'positions' ? ['多', '空', '平'] : ['买', '卖']"
            :key="v"
            :value="v"
          >
            {{ v }}
          </option>
        </select></label
      >
      <template v-if="!run">
        <label
          >方向<select v-model="draft.side" name="side">
            <option value="">全部方向</option>
            <option value="买开">买开 · 多</option>
            <option value="卖开">卖开 · 空</option>
          </select></label
        >
        <label
          >开始时间（北京）<input v-model="draft.from" name="from" type="datetime-local" step="1"
        /></label>
        <label
          >结束时间（北京）<input v-model="draft.to" name="to" type="datetime-local" step="1"
        /></label>
      </template>
    </div>
    <div v-if="more.length && !expanded" class="toolbar applied">
      <button
        v-for="[id, label] in more"
        :key="id"
        type="button"
        :aria-label="'移除' + label"
        @click="remove(id)"
      >
        {{ label }} · {{ view.filters[id as keyof typeof view.filters] }} ×
      </button>
    </div>
    <p v-if="warning" role="alert" class="negative">{{ warning }}</p>
    <p v-else-if="dirty" class="warn" role="status">条件已修改，点击查询后更新结果。</p>
  </form>
</template>
<style scoped>
.filters {
  display: grid;
  gap: 10px;
  padding: 16px var(--pad);
  font-size: 13px;
  min-width: 0;
  grid-template-columns: minmax(0, 1fr);
}
label {
  display: flex;
  gap: 8px;
  align-items: center;
}
select,
input {
  height: 32px;
  min-width: 0;
  padding: 4px 9px;
  border: 1px solid var(--el-border-color);
  background: var(--paper);
  border-radius: 7px;
  color: var(--ink);
}
.toolbar :deep(.el-select) {
  width: 205px;
}
.toolbar .el-select {
  width: 160px;
}
.toolbar .el-input {
  width: 245px;
}
.toolbar .el-button {
  margin: 0;
}
.advanced {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(210px, 1fr));
  gap: 12px;
  padding: 12px;
  background: var(--soft);
  border-radius: 8px;
}
.advanced label {
  display: grid;
  gap: 4px;
  color: var(--text);
}
.applied button {
  color: var(--accent);
  background: var(--hi);
  padding: 4px 8px;
  border-radius: 5px;
  overflow-wrap: anywhere;
  text-align: left;
}
@media (max-width: 600px) {
  .toolbar label,
  .toolbar :deep(.el-select),
  .toolbar .el-select,
  .toolbar .el-input {
    width: 100%;
  }
  .toolbar label input,
  .toolbar label select {
    flex: 1;
  }
  .toolbar > select {
    flex: 1 0 108px;
  }
  .toolbar > .grow {
    display: none;
  }
  .toolbar > .el-select {
    flex: 1 1 calc(100% - 48px);
  }
  .toolbar > .icon {
    flex: 0 0 32px;
  }
  .advanced {
    grid-template-columns: minmax(0, 1fr);
  }
}
</style>
