<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { RefreshCw } from '@lucide/vue'
import { useRead } from './useRead'
import { useSession } from './session'

const props = defineProps<{ page: string; day?: string; search?: string; title?: string }>()
const session = useSession()
const enabled = computed(
  () => session.admin && session.user?.dataProfile === 'runtime' && !!session.user.businessDay,
)
// Explicit business columns. Raw capture, replay and consumption identifiers
// are reserved for the diagnostic tools under Monitor.
const views: Record<string, [string, string, string?]> = {
  directory: [
    '核账记录',
    '交易账户 首次交易日 最近交易日 交易段数',
    '在账户关联中核对交易编号与内部账户。',
  ],
  mandates: [
    '已发生的委托',
    '交易日 交易账户 市场 合约 账簿 提交次数 提交手数',
    '历史委托不授予交易权限。',
  ],
  rates: [
    '实际计费',
    '交易日 交易账户 每手保证金 每手手续费 成交手数 手续费 已用保证金',
    '金额为原始最小单位。',
  ],
  'risk-control': ['委托处置结果', '交易日 交易账户 保留量 撤回量 拒绝量 撤销量'],
  platform: ['已接入交易通道', '交易日 市场 会话 账户数 提交数'],
  reference: ['已交易合约', '交易日 市场 合约 账户数 委托数', '市场和合约显示交易系统编号。'],
  calendar: ['实际交易日期', '市场 交易日 交易段数 委托数', '无委托的日期不能推断为休市。'],
  settlement: [
    '交易账户余额',
    '交易日 交易账户 期初 余额 可用 已用保证金 手续费',
    '原始最小单位，按段列示，不能作为正式结算单。',
  ],
  trial: [
    '费用与余额试算',
    '交易日 交易账户 记录余额 复算余额 费用差额',
    '按该段成交量及每手费用计算，金额为原始最小单位。',
  ],
  release: ['已接收交易段', '交易日 交易段 账户数 原始回执', '交易段接收状态不代表正式结算已发布。'],
  rollover: ['交易日期变更', '交易日 上段交易日 交易段 账户数'],
  parameters: ['实际计费参数', '交易日 交易账户 修订 每手保证金 每手手续费', '按原始最小单位列示。'],
  policy: ['生效版本记录', '交易日 修订 交易段', '仅列出交易实际使用的版本。'],
  approvals: ['交易段接收情况', '交易日 交易段 账户数 原始回执 待核账户数', '交易回执不代替人工审批。'],
}
type Result = {
  cut: string
  next: number
  columns: string[]
  items: (string | null)[][]
  frozen: boolean
}
const view = computed(() => views[props.page])
const columns = computed(() => {
  const cols = view.value[1].split(' ')
  if (cols.includes('交易日') && !cols.includes('交易段') && props.page !== 'calendar')
    cols.splice(cols.indexOf('交易日') + 1, 0, '交易段')
  return cols
})
const account = ref('')
const cursors = ref<number[]>([])
const cut = ref('')
function reset() {
  cursors.value = []
  cut.value = ''
}
watch([account, () => props.day, () => props.page, () => props.search], reset, { flush: 'sync' })
const url = computed(() =>
  enabled.value && view.value
    ? '/api/run/business?' +
      new URLSearchParams({
        basis: 'business',
        page: props.page,
        day: props.day || '',
        account: props.search ?? account.value,
        after: String(cursors.value.at(-1) ?? 0),
        cut: cut.value,
      })
    : '',
)
const { data, error, refresh } = useRead<Result>(url)
const rows = computed(
  () =>
    data.value?.items.map((row) =>
      Object.fromEntries(data.value!.columns.map((name, i) => [name, row[i]])),
    ) ?? [],
)
function reload() {
  reset()
  refresh()
}
function next() {
  if (data.value?.next) {
    cut.value = data.value.cut
    cursors.value.push(data.value.next)
  }
}
function display(value: string | null) {
  if (value === 'confirmed') return '已确认'
  return value ?? '不可用'
}
</script>
<template>
  <section
    v-if="enabled && view"
    class="business-rows panel"
    :aria-label="title || view[0]"
    :data-business="page"
  >
    <div class="toolbar">
      <strong>{{ title || view[0] }}</strong>
      <span v-if="view[2]" class="muted">{{ view[2] }}</span>
      <span class="grow" />
      <input
        v-if="columns.includes('交易账户') && search === undefined"
        v-model.trim="account"
        class="field"
        type="search"
        placeholder="交易账户号"
        :aria-label="view[0] + '账户号'"
        maxlength="20"
      />
      <el-button :icon="RefreshCw" :aria-label="'刷新' + view[0]" @click="reload" />
    </div>
    <p v-if="error" role="alert">{{ error }}</p>
    <p v-else-if="!data" role="status">正在查询…</p>
    <p v-else-if="data.frozen" role="alert">当前交易段尚有未决事项，已暂停办理。</p>
    <p v-else-if="!rows.length" role="status">暂无符合条件的交易数据</p>
    <template v-else>
      <div class="business-scroll">
        <table :aria-label="view[0]">
          <thead>
            <tr>
              <th v-for="name in columns" :key="name">
                {{
                  name === '原始回执'
                    ? '接收状态'
                    : name === '交易账户' && page === 'directory'
                      ? '交易编号'
                      : name
                }}
              </th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="(row, i) in rows" :key="i">
              <td v-for="name in columns" :key="name">
                <RouterLink
                  v-if="name === '交易账户' && row[name]"
                  class="link"
                  :to="{ name: 'accounts', query: { portfolio: 'run', id: row[name] } }"
                  >{{ row[name] }}</RouterLink
                >
                <RouterLink
                  v-else-if="name === '合约' && row[name]"
                  class="link"
                  :to="{
                    name: 'trading',
                    query: {
                      source: 'run',
                      day: row['交易日'],
                      contract: row[name],
                      term: row['交易段'],
                      market: row['市场'],
                      account: row['交易账户'],
                    },
                  }"
                  >{{ row[name] }}</RouterLink
                >
                <template v-else>{{ display(row[name]) }}</template>
              </td>
            </tr>
          </tbody>
        </table>
      </div>
      <div v-if="data.next || cursors.length" class="toolbar">
        <button class="btn" :disabled="!cursors.length" @click="cursors.pop()">上一页</button>
        第 {{ cursors.length + 1 }} 页
        <button class="btn" :disabled="!data.next" @click="next">下一页</button>
      </div>
    </template>
  </section>
</template>
<style scoped>
.business-rows {
  margin-top: 12px;
  min-width: 0;
  font-size: 13px;
}
.business-rows .toolbar {
  padding: 10px var(--pad);
  flex-wrap: wrap;
  gap: 10px;
}
.business-rows p {
  padding: 0 var(--pad) 14px;
}
.business-scroll {
  overflow: auto;
  max-height: 310px;
}
.business-rows table {
  white-space: nowrap;
  border-collapse: collapse;
  width: 100%;
  font-variant-numeric: tabular-nums;
}
.business-rows :is(th, td) {
  text-align: right;
  padding: 9px var(--pad);
  border-bottom: 1px solid var(--line);
}
.business-rows th {
  position: sticky;
  top: 0;
  background: var(--hi);
  z-index: 1;
}
.business-rows :is(th, td):first-child {
  text-align: left;
}
.business-rows input {
  width: 144px;
}
</style>
