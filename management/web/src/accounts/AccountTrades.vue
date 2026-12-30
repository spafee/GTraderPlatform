<script setup lang="ts">
import { computed, ref } from 'vue'
import { useRouter } from 'vue-router'
import { useRead } from '../useRead'
import { useSession } from '../session'
import type { PortfolioRow } from '../types'
import TradeTable from '../trading/TradeTable.vue'
import { parseRoute, routeQuery, endpoint, type Page, type View } from '../trading/model'
const props = defineProps<{ account: PortfolioRow }>()
const emit = defineEmits<{ close: [] }>()
const session = useSession()
const router = useRouter()
const kind = ref('orders')
const page = ref(1)
const tabs = { orders: '委托', fills: '成交', positions: '持仓' }
const view = computed(() => {
  const a = props.account
  const filters =
    'term' in a
      ? { source: 'run', day: a.day, term: a.term }
      : { source: 'platform',term:'', day: session.user?.businessDay }
  return parseRoute({
    ...filters,
    day: filters.day ?? '',
    account: a.id,
    kind: kind.value,
    page: String(page.value),
  })
})
const { data, error, refresh } = useRead<Page>(computed(() => endpoint(view.value)))
function select(key:string){kind.value=key;page.value=1}
function open(next: View) {
  emit('close')
  void router.push({ name: 'trading', query: routeQuery(next) })
}
</script>
<template>
  <el-drawer
    :model-value="true"
    :title="account.name + ' · 委托、成交与持仓'"
    size="min(1000px,96vw)"
    append-to-body
    @close="emit('close')"
  >
    <div class="toolbar">
      <button
        v-for="(title, key) in tabs"
        :key="key"
        :aria-pressed="kind === key"
        :class="['btn', { primary: kind === key }]"
        @click="select(key)"
      >
        {{ title }}
      </button>
      <button class="link" @click="open(view)">查看关联交易</button>
      <button class="link" @click="refresh">刷新</button>
    </div>
    <p class="muted">
      {{ view.filters.day }} · 账户 {{ account.id }}
      <template v-if="'term' in account">· 交易段 {{ account.term }} · 价格单位为跳</template>
    </p>
    <p v-if="error" role="alert">{{ error }}</p>
    <p v-else-if="!data" role="status">正在查询…</p>
    <template v-else>
      <TradeTable :view="view" :data="data" @trace="open" />
      <p v-if="!data.total">暂无交易记录</p>
      <el-pagination
        v-else
        :current-page="page"
        :page-size="data.size"
        :total="data.total"
        layout="prev,pager,next"
        @current-change="page = $event"
      />
    </template>
  </el-drawer>
</template>
<style scoped>
@import '../operations/table.css';
.toolbar {
  gap: 12px;
  flex-wrap: wrap;
}
.scroll {
  overflow: auto;
}
</style>
