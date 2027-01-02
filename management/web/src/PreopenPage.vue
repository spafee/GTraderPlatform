<script setup lang="ts">
import { computed, reactive, ref, shallowRef, watch, onUnmounted } from 'vue'
import { api, errorText } from './api'
import { useSession } from './session'
import { timestamp } from './format'

const labels = { blocked: '未通过', review: '待核对', ok: '已核验' }
const links: Record<string, string> = {
  交易账户: '/account-links',
  登录策略: '/mandates',
  授权回执: '/mandates',
  合约: '/reference?catalog=contract',
  最后交易日: '/reference?catalog=contract',
  品种规格: '/reference?catalog=productspec',
  交易日与时段: '/calendar',
  柜台路由: '/account-links',
  柜台连接: '/counter-accounts',
  结算汇率: '/reference?catalog=fx',
  保证金与手续费: '/rates',
  一手买开试算: '/funds',
  模拟业务日: '/rollover',
  上日结算: '/rollover?schedule=1&families=1',
  当前待上场: '/rollover?schedule=1&portfolio=1',
}
type Scenario = {
  account: string
  trader: string
  day: string
  at: string
  contract: string
  price: string
}
type Result = {
  previous?: string
  scenario: Scenario
  checked: string
  items: { item: string; state: keyof typeof labels; detail: string }[]
}
const form = reactive({
  trader: '',
  account: '',
  contract: '',
  day: useSession().user?.businessDay ?? '',
  local: '',
  price: '',
})
const report = shallowRef<Result>()
const busy = ref(false)
const error = ref('')
const filter = ref<'all' | 'issues'>('all')
const visible = computed(
  () => report.value?.items.filter((x) => filter.value === 'all' || x.state !== 'ok') ?? [],
)
const counts = computed(() =>
  Object.keys(labels).map((k) => ({
    key: k,
    label: labels[k as keyof typeof labels],
    count: report.value?.items.filter((x) => x.state === k).length ?? 0,
  })),
)
let pending: AbortController | undefined
function clear() {
  pending?.abort()
  pending = undefined
  report.value = undefined
  error.value = ''
  busy.value = false
  filter.value = 'all'
}
watch(form, clear, { flush: 'sync' })
onUnmounted(clear)
async function inspect() {
  clear()
  const controller = new AbortController()
  pending = controller
  busy.value = true
  const { local, ...fields } = form
  const input: Scenario = { ...fields, at: local + ':00+08:00' }
  try {
    const data = await api<Result>('/api/mandates/preopen', {
      method: 'POST',
      body: JSON.stringify(input),
      signal: controller.signal,
    })
    if (pending !== controller) return
    if (
      (Object.keys(input) as (keyof Scenario)[]).some((k) => input[k] !== data.scenario?.[k]) ||
      !data.items?.length ||
      data.items.some((i) => !Object.hasOwn(labels, i.state))
    )
      throw new Error('返回的核对场景不一致，请重新检查')
    report.value = data
  } catch (e) {
    if (pending === controller) error.value = errorText(e)
  } finally {
    if (pending === controller) {
      pending = undefined
      busy.value = false
    }
  }
}
</script>
<template>
  <div class="preopen">
    <section class="panel">
      <h2>拟交易场景</h2>
      <p>按一手手工限价买开、投机用途核对。交易日按市场归属填写，夜盘请使用实际发生的自然日。</p>
      <form @submit.prevent="inspect">
        <label>交易员<input v-model.trim="form.trader" required autocomplete="off" /></label>
        <label>子账户<input v-model.trim="form.account" required autocomplete="off" /></label>
        <label>合约<input v-model.trim="form.contract" required /></label>
        <label>试算价格<input v-model.trim="form.price" inputmode="decimal" required /></label>
        <label>交易日<input v-model="form.day" type="date" required /></label>
        <label
          >拟交易时刻（北京时间）<input v-model="form.local" type="datetime-local" required
        /></label>
        <el-button native-type="submit" type="primary" :loading="busy">开始检查</el-button>
      </form>
      <p v-if="error" role="alert" class="negative">{{ error }}</p>
    </section>
    <section v-if="report" class="panel">
      <div class="heading">
        <h2>检查结果</h2>
        <span class="muted">快照 {{ timestamp(report.checked) }}（北京）</span>
        <el-checkbox :model-value="filter === 'issues'" @change="filter = $event ? 'issues' : 'all'"
          >只看异常和待核对</el-checkbox
        >
      </div>
      <div class="summary" role="status">
        <strong v-for="entry in counts" :key="entry.key" :class="entry.key"
          >{{ entry.label }} {{ entry.count }}</strong
        >
      </div>
      <table aria-label="开盘前检查结果">
        <thead>
          <tr>
            <th>检查项</th>
            <th>状态</th>
            <th>核对依据</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="row in visible" :key="row.item">
            <th>
              <router-link
                v-if="links[row.item]"
                :to="
                  row.item === '上日结算' && report.previous
                    ? links[row.item] + '&day=' + report.previous
                    : links[row.item]
                "
                >{{ row.item }}</router-link
              >
              <span v-else>{{ row.item }}</span>
            </th>
            <td :class="row.state">{{ labels[row.state] }}</td>
            <td>{{ row.detail }}</td>
          </tr>
        </tbody>
      </table>
      <p v-if="!visible.length">当前筛选没有检查项。</p>
      <p>只读模拟检查，不提交委托、不冻结资金。检查结果不代表实盘柜台在线或交易核心已接受委托。</p>
    </section>
  </div>
</template>
<style scoped>
.preopen {
  display: grid;
  gap: var(--gap);
  min-width: 0;
  grid-template-columns: minmax(0, 1fr);
}
.panel {
  padding: var(--pad);
  min-width: 0;
}
h2 {
  font-size: 16px;
  margin: 0;
}
p {
  color: var(--muted);
  margin: 10px 0;
  line-height: 1.65;
}
form {
  display: grid;
  gap: 14px;
  grid-template-columns: repeat(auto-fit, minmax(min(100%, 180px), 1fr));
  align-items: end;
  margin-top: 16px;
}
label {
  display: grid;
  gap: 6px;
  min-width: 0;
}
input {
  min-width: 0;
  width: 100%;
  padding: 6px 9px;
  font: inherit;
  border: 1px solid var(--el-border-color);
  border-radius: 6px;
  color: var(--ink);
  background: var(--paper);
  height: 34px;
}
input:focus-visible {
  outline: 2px solid var(--accent);
}
.heading,
.summary {
  display: flex;
  align-items: center;
  gap: 6px 18px;
  flex-wrap: wrap;
}
.summary {
  margin: 12px 0;
  font-variant-numeric: tabular-nums;
}
.blocked,
.negative {
  color: var(--down);
}
.review {
  color: var(--warn);
}
.ok {
  color: var(--up);
}
table {
  table-layout: fixed;
  width: 100%;
  min-width: 0;
  border-collapse: collapse;
}
th,
td {
  text-align: left;
  white-space: normal;
  overflow-wrap: anywhere;
  padding: 9px 6px;
  border-bottom: 1px solid var(--line);
}
th:first-child {
  width: clamp(84px, 22%, 170px);
}
th:nth-child(2) {
  width: clamp(68px, 16%, 110px);
}
a {
  color: var(--accent);
  text-decoration: none;
}
a:hover {
  text-decoration: underline;
}
</style>
