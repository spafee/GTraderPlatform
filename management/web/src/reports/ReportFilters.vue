<script setup lang="ts">
import { useSession } from '../session'
import { computed, ref, shallowRef, watch } from 'vue'
import { Search, SlidersHorizontal } from '@lucide/vue'
import AccountPicker from '../shared/AccountPicker.vue'
import {
  copy,
  dimension,
  fixedPeriod,
  fresh,
  groupLabel,
  issue,
  options,
  periods,
  signature,
  type Kind,
  type Query,
} from './model'

const session = useSession()
const props = defineProps<{ kind: Kind; applied: Query; groups: string[] }>()
const emit = defineEmits<{ apply: [query: Query]; dirty: [changed: boolean] }>()
function editing(query: Query) {
  const draft = copy(query)
  for (const col of props.kind.dimensions) draft.filters[col.key] ??= ''
  return draft
}
const draft = ref(editing(props.applied))
const dirty = computed(() => signature(draft.value) !== signature(props.applied))
const expanded = shallowRef(false)
const error = shallowRef('')
const more = computed(() => props.kind.dimensions.filter((c) => !['account', 'group'].includes(c.key)))
const appliedMore = computed(() => more.value.filter((item) => props.applied.filters[item.key]))
const has = (key: string) => props.kind.dimensions.some((col) => col.key === key)
watch(
  () => props.applied,
  (q) => {
    draft.value = editing(q)
    error.value = ''
  },
)
watch(dirty, (v) => emit('dirty', v))
watch(
  () => signature(draft.value),
  () => {
    error.value = ''
  },
)
function apply(query: Query) {
  const next = copy(query)
  error.value = issue(next, props.kind)
  if (!error.value) emit('apply', next)
}
function first(key: string) {
  draft.value.groups = [key, ...draft.value.groups.filter((k) => k !== key)]
}
function remove(key: string) {
  draft.value.filters[key] = ''
  apply(draft.value)
}
</script>
<template>
  <form class="filters" @submit.prevent="apply(draft)">
    <div class="bar">
      <div class="dates">
        <input v-model="draft.from" class="entry" type="date" aria-label="报表起始日" required /> 至
        <input v-model="draft.to" class="entry" type="date" aria-label="报表截止日" required />
      </div>
      <select
        class="entry"
        aria-label="统计周期"
        v-model="draft.period"
        :disabled="!!fixedPeriod(kind.key)"
        @change="draft.filters.period = ''"
      >
        <option v-for="(text, key) in periods" :key="key" :value="key">按{{ text }}</option>
      </select>
      <AccountPicker
        v-if="has('account')"
        v-model="draft.filters.account"
        :runtime="kind.key.startsWith('run')"
        label="全部可见账户"
        class="account"
      />
      <select
        v-if="has('group')"
        class="entry groups"
        v-model="draft.filters.group"
        aria-label="报表账户组"
      >
        <option value="">全部账户组</option>
        <option
          v-if="draft.filters.group && !groups.includes(draft.filters.group)"
          :value="draft.filters.group"
        >
          {{ draft.filters.group }}
        </option>
        <option v-for="group in groups" :key="group" :value="group">{{ group }}</option>
      </select>
      <el-button :icon="SlidersHorizontal" :aria-expanded="expanded" @click="expanded = !expanded">{{
        expanded ? '收起条件' : '维度与筛选'
      }}</el-button>
      <el-button native-type="submit" type="primary" :icon="Search">查询</el-button>
      <button type="button" class="link" @click="apply(fresh(kind, session.user?.businessDay))">
        重置
      </button>
    </div>
    <div v-if="expanded" class="advanced">
      <div class="bar">
        <strong>分组顺序</strong>
        <button
          v-for="(key, i) in draft.groups"
          :key="key"
          type="button"
          class="chip"
          :disabled="i === 0"
          :aria-label="'将' + groupLabel(kind, key) + '移至首位'"
          @click="first(key)"
        >
          {{ i + 1 }} · {{ groupLabel(kind, key) }}{{ i ? ' ↑' : '' }}
        </button>
        <span class="muted">最多 5 个维度，点击上方分组可置顶。</span>
      </div>
      <div class="bar checks">
        <label v-for="col in kind.dimensions" :key="col.key">
          <input
            type="checkbox"
            v-model="draft.groups"
            :value="col.key"
            :aria-label="'按' + col.label + '分组'"
            :disabled="
              col.key === 'currency' || (!draft.groups.includes(col.key) && draft.groups.length >= 5)
            "
          />
          {{ col.label }}{{ col.key === 'currency' ? '（必选）' : '' }}
        </label>
      </div>
      <div v-if="more.length" class="grid">
        <label v-for="col in more" :key="col.key"
          >{{ col.label }}
          <select
            v-if="options(kind.key, col.key)"
            v-model="draft.filters[col.key]"
            :name="col.key"
            :aria-label="'筛选' + col.label"
            class="entry"
          >
            <option value="">全部</option>
            <option v-for="(text, value) in options(kind.key, col.key)" :key="value" :value="value">
              {{ text }}
            </option>
          </select>
          <input
            v-else
            v-model.trim="draft.filters[col.key]"
            :type="col.key === 'period' ? 'date' : 'text'"
            :placeholder="col.key === 'currency' ? '如 CNY' : col.note || '精确匹配'"
            :aria-label="'筛选' + col.label"
            :name="col.key"
            :maxlength="col.key === 'currency' ? 3 : 60"
            autocomplete="off"
            class="entry"
            @change="
              col.key === 'currency' && (draft.filters.currency = draft.filters.currency.toUpperCase())
            "
          />
        </label>
      </div>
      <label class="detail"><input v-model="draft.detail" type="checkbox" />直接查询底层明细</label>
    </div>
    <div class="bar basis">
      <span
        >{{ applied.detail ? '明细查询' : '分组汇总' }} ·
        {{ applied.groups.map((key) => groupLabel(kind, key)).join(' / ') }}</span
      >
      <template v-if="!expanded">
        <button
          v-for="col in appliedMore"
          :key="col.key"
          class="chip"
          type="button"
          :aria-label="'移除' + col.label + '条件'"
          @click="remove(col.key)"
        >
          {{ col.label }} · {{ dimension(col.key, applied.filters[col.key]) }} ×
        </button>
      </template>
      <span v-if="error" class="negative" role="alert">{{ error }}</span>
      <template v-if="dirty">
        <span v-if="!error" class="warn" role="status">条件有改动，查询后更新结果。</span>
        <button type="button" class="link" @click="draft = editing(applied)">撤销改动</button>
      </template>
    </div>
  </form>
</template>
<style scoped>
@import './report.css';
.filters {
  padding: 15px var(--pad) 10px;
}
.dates {
  display: flex;
  gap: 6px;
  align-items: center;
  max-width: 100%;
}
.account {
  width: 200px;
  max-width: 100%;
}
.groups {
  width: 140px;
}
.advanced {
  background: var(--soft);
  padding: 12px;
  border-radius: 8px;
  margin-top: 12px;
  font-size: 13px;
}
.chip {
  color: var(--accent);
  background: var(--hi);
  padding: 4px 8px;
  border-radius: 6px;
  overflow-wrap: anywhere;
  text-align: left;
}
.chip:disabled {
  cursor: default;
}
.checks {
  gap: 6px 20px;
  margin: 10px 0;
}
.checks label,
.detail {
  display: inline-flex;
  gap: 6px;
  align-items: center;
  min-height: 28px;
}
.grid {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(155px, 1fr));
  gap: 10px;
  margin-bottom: 8px;
}
.grid label {
  display: grid;
  gap: 5px;
  color: var(--text);
  min-width: 0;
}
.basis {
  margin-top: 10px;
  color: var(--muted);
}
@media (max-width: 600px) {
  .account {
    width: 100%;
  }
  .dates {
    width: 100%;
  }
  .dates input {
    flex: 1;
    padding-inline: 4px;
  }
  .groups {
    flex: 1;
  }
}
</style>
