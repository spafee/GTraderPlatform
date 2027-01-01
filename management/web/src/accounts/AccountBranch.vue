<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import { useRead } from '../useRead'
type Node = {
  id: string
  name: string
  level: string
  purpose: string
  status: string
  selectable: boolean
  children: number
}
const props = defineProps<{ filter: string; parent?: string }>()
const emit = defineEmits<{ pick: [id: string] }>()
const expanded = shallowRef(''),
  page = shallowRef(1)
watch(
  () => props.filter,
  () => {
    page.value = 1
    expanded.value = ''
  },
)
watch(page, () => (expanded.value = ''))
const path = computed(
  () => '/api/account-tree?' + props.filter + '&page=' + page.value + '&parent=' + (props.parent || ''),
)
const { data, error, refresh } = useRead<{ items: Node[]; more: boolean }>(path)
</script>
<template>
  <div :class="{ nested: parent }">
    <p v-if="error" role="alert">
      {{ error }} <button type="button" class="link" @click="refresh">重试</button>
    </p>
    <p v-else-if="!data" role="status">正在读取账户…</p>
    <template v-else>
      <p v-if="!data.items.length" class="muted">没有符合条件的账户</p>
      <template v-for="a in data.items" :key="a.id">
        <div class="node">
          <button type="button" class="pick" :disabled="!a.selectable" @click="emit('pick', a.id)">
            <strong>{{ a.name }}</strong> · {{ a.id }}
            <small
              >{{ a.level }} · {{ a.purpose }} · {{ a.status
              }}{{ a.selectable ? '' : ' · 仅下级匹配' }}</small
            >
          </button>
          <button
            type="button"
            v-if="!parent && a.children"
            class="link"
            :aria-expanded="expanded === a.id"
            :aria-label="(expanded === a.id ? '收起' : '展开') + a.id + '的子账户'"
            @click="expanded = expanded === a.id ? '' : a.id"
          >
            {{ expanded === a.id ? '收起' : '展开' }} {{ a.children }} 户
          </button>
        </div>
        <AccountBranch
          v-if="!parent && expanded === a.id && a.children"
          :parent="a.id"
          :filter="filter"
          @pick="emit('pick', $event)"
        />
      </template>
    </template>
    <div v-if="page > 1 || data?.more" class="pages">
      <button type="button" class="link" :disabled="page === 1" @click="page--">上一页</button>
      第 {{ page }} 页
      <button type="button" class="link" :disabled="!data?.more" @click="page++">下一页</button>
    </div>
  </div>
</template>
<style scoped>
.nested {
  margin-left: 14px;
  padding-left: 10px;
  border-left: 2px solid #bbcff9;
}
.node,
.pages {
  display: flex;
  align-items: center;
  gap: 10px;
  border-bottom: 1px solid #e5ebf5;
}
.pages {
  justify-content: center;
  padding: 8px;
}
.pick {
  padding: 9px 4px;
  text-align: left;
  flex: 1;
  overflow-wrap: anywhere;
  color: inherit;
  background: transparent;
  border: 0;
}
.pick:enabled:hover,
.pick:focus-visible {
  background: #eef4ff;
  color: #2455cf;
}
.pick:disabled {
  opacity: 0.75;
}
small {
  display: block;
  margin-top: 3px;
  color: #536689;
}
</style>
