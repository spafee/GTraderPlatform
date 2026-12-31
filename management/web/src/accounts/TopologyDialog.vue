<script setup lang="ts">
import { computed, reactive, shallowRef } from 'vue'
import { ElMessage, ElMessageBox } from 'element-plus'
import { api, ApiError, errorText } from '../api'
import { useRead } from '../useRead'
import { fields } from '../reconcile/model'
import { type Edit, type Counter, type Statement, type Topology } from './topology'
const props = defineProps<{ action: Edit; data: Topology }>()
const emit = defineEmits<{ close: [refresh: boolean] }>()
const action = props.action
const title =
  action.kind === 'counter'
    ? action.counter
      ? '编辑柜台账户'
      : '新增柜台账户'
    : action.kind === 'route'
      ? '配置主账户路由'
      : action.kind === 'book'
        ? '柜台资金与交易明细'
        : action.account
          ? '解除交易编号关联'
          : '关联内部账户'
const counter = reactive<Counter>(
  action.kind === 'counter' && action.counter
    ? { ...action.counter }
    : {
        code: '',
        name: '',
        vendor: 'CTP',
        broker: '',
        external: '',
        login: '',
        trade: '',
        quote: '',
        credential: '',
        enabled: true,
        version: 0,
      },
)
const labels = {
  code: '柜台账户代码',
  name: '账户名称',
  broker: '期货公司代码',
  external: '交易账号',
  login: '登录账号',
  credential: '凭据引用',
  trade: '交易前置地址',
  quote: '行情前置地址',
}
const hints: Partial<typeof labels> = {
  credential: '仅填引用名，禁止填写密码',
  trade: 'tcp://主机:端口',
  quote: 'tcp://主机:端口',
}
const master = action.kind === 'route' ? action.master : undefined
const direct = shallowRef(master?.direct ?? false)
const routes = reactive(master?.routes.map((r) => ({ ...r })) ?? [])
const accountID = shallowRef(action.kind === 'source' ? (action.account?.id ?? '') : '')
const choices = computed(() => props.data.accounts.filter((a) => !a.original && a.level !== '独立账户'))
const book = useRead<Statement>(
  shallowRef(
    action.kind === 'book'
      ? '/api/counter-accounts/statement?code=' + encodeURIComponent(action.counter.code)
      : '',
  ),
)
const current = computed(() => book.data.value)
const csv = shallowRef(''),
  details = shallowRef(''),
  reason = shallowRef(''),
  busy = shallowRef(false),
  locked = shallowRef(false),
  error = shallowRef('')
const selected = shallowRef('持仓')
const available = computed(() => props.data.counters.filter((c) => c.enabled))
function close() {
  if (!busy.value) emit('close', locked.value)
}
async function save() {
  if (busy.value || locked.value || !reason.value.trim()) return
  error.value = ''
  let path = '',
    payload: object,
    summary = ''
  if (action.kind === 'counter') {
    path = 'counter-accounts'
    payload = { ...counter }
    summary = [
      counter.name,
      counter.vendor,
      counter.broker,
      counter.external,
      counter.enabled ? '启用' : '停用',
      counter.trade,
      counter.quote,
    ].join(' · ')
  } else if (action.kind === 'route') {
    const rows = routes.map((r) => ({
      ...r,
      version: available.value.find((c) => c.code === r.counter)?.version,
    }))
    if (new Set(rows.map((r) => r.market)).size !== rows.length) {
      error.value = '同一市场只能配置一次'
      return
    }
    path = 'account-links/routes'
    payload = {
      account: action.master.id,
      version: action.master.version,
      direct: direct.value,
      routes: rows,
    }
    summary =
      action.master.id +
      ' · ' +
      (direct.value ? '允许主账户直接交易' : '关闭主账户直接交易') +
      ' · ' +
      (rows.map((r) => r.market + ' → ' + r.counter).join('，') || '清空路由，所有子账户同步失去路由')
  } else if (action.kind === 'source') {
    const row = props.data.accounts.find((a) => a.id === accountID.value)
    if (!row) return
    path = 'account-links/source'
    payload = {
      run: props.data.run,
      original: action.account ? '' : action.original,
      previous: row.original,
      account: row.id,
      version: row.version,
    }
    summary = props.data.run + ' · ' + action.original + ' ↔ ' + row.name + ' ' + row.id
  } else {
    if (!current.value?.template) return
    path = 'counter-accounts/statement'
    payload = {
      code: action.counter.code,
      previous: current.value.previous,
      basis: current.value.basis,
      csv: csv.value,
      details: details.value,
    }
    summary =
      action.counter.name +
      ' · ' +
      action.counter.external +
      ' · 登记新账单，旧对账将失效。' +
      (!details.value ? '本次不含持仓和交易记录。' : '')
  }
  busy.value = true
  try {
    if (
      !(await ElMessageBox.confirm(summary + '。原因：' + reason.value, title, {
        confirmButtonText: '确认保存',
        cancelButtonText: '返回修改',
      }).then(
        () => true,
        () => false,
      ))
    )
      return
    await api('/api/' + path, {
      method: path.startsWith('account-links') ? 'PUT' : 'POST',
      body: JSON.stringify({ ...payload, reason: reason.value.trim() }),
    })
    ElMessage.success('已保存，操作已记入日志')
    emit('close', true)
  } catch (e) {
    locked.value = !(e instanceof ApiError) || [0, 409].includes(e.status) || e.status >= 500
    error.value = errorText(e) + (locked.value ? '。请关闭窗口，刷新并核对记录。' : '')
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    :title="title"
    :width="action.kind === 'book' ? 'min(1060px,96vw)' : 'min(650px,95vw)'"
    append-to-body
    :close-on-click-modal="false"
    :before-close="close"
  >
    <form class="topology edit-grid" @submit.prevent="save">
      <template v-if="action.kind === 'counter'">
        <label
          >柜台类型<select name="vendor" :disabled="!!counter.version" v-model="counter.vendor">
            <option value="CTP">CTP</option>
            <option value="TAP">易盛 TAP</option>
          </select></label
        >
        <label
          >配置状态<select v-model="counter.enabled">
            <option :value="true">启用</option>
            <option :value="false">停用</option>
          </select></label
        >
        <label v-for="(label, key) in labels" :key="key"
          >{{ label
          }}<input
            required
            autocomplete="off"
            :name="key"
            v-model.trim="counter[key]"
            :disabled="!!counter.version && ['code', 'broker', 'external'].includes(key)"
            :placeholder="hints[key]"
            :maxlength="['trade', 'quote'].includes(key) ? 200 : 48"
        /></label>
        <p class="wide muted">
          代码、期货公司、柜台类型和交易账号保存后不可改。登录认证使用凭据引用，仅限离线配置。
        </p>
      </template>
      <template v-else-if="action.kind === 'route'">
        <strong class="wide">{{ action.master.name }} · {{ action.master.id }}</strong>
        <label class="wide"
          ><input type="checkbox" name="direct" v-model="direct" /> 允许主账户直接交易</label
        >
        <p class="wide muted">
          子账户继承以下全部市场路由。关闭直接交易仅限制主账户本身。变更后须重新核对柜台分账及账户授权。
        </p>
        <div v-for="(r, i) in routes" :key="i" class="wide route-line">
          <select required v-model="r.market" aria-label="市场">
            <option value="" disabled>选择市场</option>
            <option
              v-for="m in data.markets"
              :key="m"
              :disabled="routes.some((other) => other !== r && other.market === m)"
            >
              {{ m }}
            </option>
          </select>
          <select required v-model="r.counter" aria-label="目标柜台">
            <option value="" disabled>选择柜台</option>
            <option v-for="c in available" :value="c.code" :key="c.code">
              {{ c.name }} · {{ c.code }} · {{ c.external }}
            </option>
          </select>
          <button class="link" type="button" @click="routes.splice(i, 1)">移除</button>
        </div>
        <div class="wide">
          <el-button
            :disabled="!available.length || routes.length >= data.markets.length"
            @click="routes.push({ market: '', counter: '', version: 0 })"
            >添加市场</el-button
          >
          <span v-if="!available.length || !data.markets.length">请先维护市场和可用柜台。</span>
        </div>
      </template>
      <template v-else-if="action.kind === 'source'">
        <p class="wide">{{ data.run }} · 交易编号 {{ action.original }}</p>
        <p v-if="action.account" class="wide">
          解除与 {{ action.account.name }}（{{ action.account.id }}）的关联
        </p>
        <label v-else class="wide"
          >内部账户<select required v-model="accountID">
            <option value="" disabled>
              {{ choices.length ? '请选择' : '请先开立未关联的内部主账户或子账户' }}
            </option>
            <option v-for="a in choices" :value="a.id" :key="a.id">
              {{ a.name }} · {{ a.id }} · {{ a.level }}
            </option>
          </select></label
        >
        <p class="wide muted">仅改变编号对应关系。不会导入资金、持仓或改变登录权限。</p>
      </template>
      <template v-else>
        <strong class="wide">{{ action.counter.name }} · {{ action.counter.external }}</strong>
        <p v-if="book.error.value" role="alert" class="wide negative">{{ book.error.value }}</p>
        <p v-else-if="!current" class="wide">正在读取…</p>
        <template v-else>
          <p class="wide">
            {{
              current.previous
                ? '账单 #' +
                  current.previous +
                  ' · ' +
                  current.day +
                  (current.current ? ' · 当前有效' : ' · 已失效，仅供查阅')
                : '尚未登记账单'
            }}
          </p>
          <div v-if="current.totals" class="wide overflow">
            <table aria-label="柜台及分账">
              <thead>
                <tr>
                  <th>账户</th>
                  <th>币种</th>
                  <th v-for="label in fields" :key="label">{{ label }}</th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="(row, ccy) in current.totals" :key="ccy">
                  <th>柜台总账</th>
                  <th>{{ ccy }}</th>
                  <th v-for="(_, k) in fields" :key="k">{{ row[k] }}</th>
                </tr>
                <template v-for="(values, id) in current.splits" :key="id"
                  ><tr v-for="(row, ccy) in values" :key="ccy">
                    <td>
                      <RouterLink class="link" :to="{ path: '/reconcile', query: { account: id } }">{{
                        id
                      }}</RouterLink>
                    </td>
                    <td>{{ ccy }}</td>
                    <td v-for="(_, k) in fields" :key="k">{{ row[k] }}</td>
                  </tr></template
                >
              </tbody>
            </table>
          </div>
          <div class="wide toolbar">
            <el-button
              v-for="kind in ['持仓', '委托', '成交']"
              :key="kind"
              :type="selected === kind ? 'primary' : 'default'"
              @click="selected = kind"
              >{{ kind }}</el-button
            >
          </div>
          <div class="wide overflow" v-if="current.details?.some((f) => f.kind === selected)">
            <table :aria-label="'柜台' + selected">
              <thead>
                <tr>
                  <th>账户</th>
                  <th>市场</th>
                  <th>合约</th>
                  <th>编号</th>
                  <th>方向</th>
                  <th>手数</th>
                  <th>价格</th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="(f, i) in current.details.filter((f) => f.kind === selected)" :key="i">
                  <td>{{ f.account === 'TOTAL' ? '柜台合计' : f.account }}</td>
                  <td>{{ f.market }}</td>
                  <td>{{ f.contract }}</td>
                  <td>{{ f.reference }}</td>
                  <td>{{ f.side }}</td>
                  <td>{{ f.quantity }}</td>
                  <td>{{ f.price }}</td>
                </tr>
              </tbody>
            </table>
          </div>
          <p v-else class="wide muted">未提供{{ selected }}记录</p>
          <template v-if="current.template">
            <div class="wide">
              <strong>登记柜台分账</strong>　<button
                type="button"
                class="link"
                @click="csv = current.template"
              >
                填入资金模板
              </button>
            </div>
            <label class="wide"
              >资金 CSV · 按模板逐行填写柜台总账与每户分账，金额使用币种原单位<textarea
                rows="5"
                required
                v-model="csv"
                spellcheck="false"
                :placeholder="current.template"
              />
            </label>
            <label class="wide"
              >交易明细 CSV · 可选，持仓需分别填 TOTAL 和各户手数，方向填多、空，持仓编号填
              -，委托和成交填买、卖<textarea
                rows="3"
                v-model="details"
                spellcheck="false"
                :placeholder="current.header"
              />
            </label>
          </template>
          <p class="wide muted" v-else>请先关联主账户，并确认所有关联账户都有当日分币种资金账簿。</p>
        </template></template
      >
      <template v-if="action.kind !== 'book' || current?.template">
        <label class="wide"
          >操作原因<input
            required
            name="reason"
            v-model.trim="reason"
            maxlength="200"
            autocomplete="off"
        /></label>
      </template>
      <p role="alert" class="wide negative" v-if="error">{{ error }}</p>
      <div class="wide toolbar">
        <span class="grow" /><el-button :disabled="busy" @click="close">关闭</el-button>
        <el-button
          v-if="action.kind !== 'book' || current?.template"
          :disabled="locked"
          :loading="busy"
          native-type="submit"
          type="primary"
          >复核并保存</el-button
        >
      </div>
    </form>
  </el-dialog>
</template>
