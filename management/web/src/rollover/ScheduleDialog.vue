<script setup lang="ts">
import { computed, ref, shallowRef, watch } from 'vue'
import { ElMessage } from 'element-plus'
import { api, ApiError, errorText } from '../api'
import { bindingIssue, matchesTariffs, type Binding, type Tariffs } from './ledger'
import { canPlan, confirmedRates, planBinding, type Ledger } from './portfolio'
import DailyStatement from './DailyStatement.vue'
import TariffPanel from './TariffPanel.vue'
import {
  allowed,
  canReview,
  display,
  draftOf,
  labels,
  offsets,
  points,
  sameScope,
  scopes,
  validate,
  versionStates,
  type Access,
  type Dialog,
  type Market,
  type Version,
} from './schedule'

const props = defineProps<{
  dialog: Dialog
  market: Market
  versions: Version[]
  access: Access
  existingBinding?: Binding
  ledger?: Ledger
  batch?: Ledger[]
}>()
const emit = defineEmits<{ close: [changed: boolean] }>()
// Preserve the reviewed market, base version and batch even if a refresh was in flight.
const { dialog, market, versions } = props
const item = dialog.kind === 'version' ? dialog.item : undefined
const run = dialog.kind === 'run' ? dialog.item : undefined
const batch = props.batch
const quotes = shallowRef<Tariffs[]>([])
const planIDs = shallowRef<string[]>([])
const title = batch
  ? '批量申请调度计划'
  : item
    ? '计划版本 #' + item.id
    : dialog.kind === 'run'
      ? labels[dialog.action] + ' · 批次 #' + dialog.item.id
      : '申请调度计划'
const allowedNow = computed(() => {
  if (dialog.kind === 'new') return props.access.execute && !planIDs.value.length
  if (dialog.kind === 'run') return allowed(dialog.item, dialog.action, props.access)
  return props.access.review && canReview(dialog.item, props.access.username)
})
const daily = versions.find((v) => v.state === 'active' && v.scope === 'daily')
const day = shallowRef(item?.day ?? run?.day ?? daily?.day ?? market.day)
const scope = shallowRef<Version['scope']>(item?.scope ?? 'daily')
const active = computed(() =>
  versions.find((v) => v.state === 'active' && sameScope(v, scope.value, day.value)),
)
const pending = computed(() =>
  versions.find((v) => v.state === 'pending' && sameScope(v, scope.value, day.value)),
)
const source = computed(() => active.value ?? daily)
const enabled = shallowRef(item?.enabled ?? true)
const plan = ref(draftOf(item?.plan ?? run?.plan ?? source.value?.plan))
const preset = computed(
  () =>
    props.existingBinding ??
    source.value?.binding ??
    (props.ledger
      ? { account: props.ledger.account, contract: props.ledger.contract, fillPrice: '' }
      : undefined),
)
const bound = shallowRef(!!preset.value)
const binding = ref<Binding>(emptyOrCopy())
function emptyOrCopy(): Binding {
  return preset.value ? { ...preset.value } : { account: '', contract: '', fillPrice: '' }
}
const preview = shallowRef<Tariffs>()
const snapshot = computed(() => {
  const entry = item ?? run
  if (entry)
    return matchesTariffs(entry.binding, entry.day, entry.rates, entry.next) ? entry.rates : undefined
  return preview.value
})
const reason = shallowRef('')
const issue = shallowRef('')
const busy = shallowRef(false)
const blocked = shallowRef(false)
const verifying = shallowRef('')
const editing = computed(() => dialog.kind === 'new' && !verifying.value)
const review = !!item || (dialog.kind === 'run' && dialog.action === 'approve')
const reasonLabel = review ? '复核意见' : run ? '操作原因' : '申请原因'
const timed = computed(() => points.some((key) => plan.value[key].mode === 'timed'))
const validation = computed(() => {
  if (dialog.kind !== 'new') return ''
  if (batch && (!batch.length || !batch.every((row) => canPlan(row, batch[0]))))
    return '请只选择同一市场与合约的已登记账簿'
  if (!day.value) return '请选择交易日'
  if (pending.value) return '已有同范围计划 #' + pending.value.id + ' 等待复核'
  if (!enabled.value && !active.value?.enabled) return '当前没有可停用的同范围计划'
  if (enabled.value && bound.value) {
    const problem = bindingIssue(binding.value)
    if (problem) return problem
  }
  return enabled.value ? validate(plan.value) : ''
})
const valid = computed(
  () => !!reason.value.trim() && !validation.value && !blocked.value && allowedNow.value,
)
watch([scope, active], () => {
  if (dialog.kind !== 'new') return
  bound.value = !!preset.value
  binding.value = emptyOrCopy()
  plan.value = draftOf(source.value?.plan)
  enabled.value = true
})
async function batchPreview(rows: Ledger[]) {
  const result: Tariffs[] = []
  // Bound outstanding preview requests. The submission carries the exact reviewed snapshots.
  for (let i = 0; i < rows.length; i += 3) {
    const group = await Promise.all(
      rows.slice(i, i + 3).map(async (row) => {
        try {
          const rates = await api<Tariffs>('/api/market-schedule/preview', {
            method: 'POST',
            body: JSON.stringify({
              market: row.stream,
              day: day.value,
              binding: planBinding(row, binding.value.fillPrice),
            }),
          })
          if (!confirmedRates(row, day.value, binding.value.fillPrice, rates))
            throw new Error('账户、合约、成交价或分配本金与预览不一致')
          return rates
        } catch (e) {
          throw new Error(row.stream + ' · ' + row.account + ' · ' + errorText(e))
        }
      }),
    )
    result.push(...group)
  }
  if (
    !result.every(
      (r) =>
        r.next.day === result[0].next.day &&
        r.current.mark === result[0].current.mark &&
        r.current.priceRevision === result[0].current.priceRevision,
    )
  )
    throw new Error('各账簿的交易日历或结算价不一致，请刷新后核对')
  return result
}
async function verify(decision: string) {
  if (!valid.value || busy.value) return
  issue.value = ''
  if (dialog.kind === 'new' && enabled.value && bound.value) {
    busy.value = true
    preview.value = undefined
    const payload = JSON.stringify({ market: market.market, day: day.value, binding: binding.value })
    try {
      if (batch) {
        quotes.value = []
        quotes.value = await batchPreview(batch)
      } else {
        const result = await api<Tariffs>('/api/market-schedule/preview', {
          method: 'POST',
          body: payload,
        })
        if (!matchesTariffs(binding.value, day.value, result))
          throw new Error('费率快照与申请不一致，请核对账户、合约及交易日')
        preview.value = result
      }
    } catch (e) {
      issue.value = errorText(e)
      return
    } finally {
      busy.value = false
    }
  }
  verifying.value = decision
}
async function save() {
  if (!valid.value || busy.value || !verifying.value) return
  let path = 'plans'
  let body: Record<string, unknown>
  if (batch) {
    if (
      !batch.every((row, i) => confirmedRates(row, day.value, binding.value.fillPrice, quotes.value[i]))
    ) {
      issue.value = '请返回修改并重新核对费率版本'
      return
    }
    path = 'portfolio/plans'
    body = {
      items: batch.map((row, i) => ({
        binding: planBinding(row, binding.value.fillPrice),
        rates: quotes.value[i],
        market: row.stream,
        day: day.value,
        scope: scope.value,
        enabled: true,
        base: '',
        plan: plan.value,
        reason: reason.value.trim(),
      })),
    }
  } else if (dialog.kind === 'new') {
    if (enabled.value && bound.value && !matchesTariffs(binding.value, day.value, preview.value)) {
      issue.value = '请返回修改并重新核对费率版本'
      return
    }
    body = {
      ...(enabled.value && bound.value ? { binding: binding.value, rates: preview.value } : {}),
      market: market.market,
      scope: scope.value,
      day: day.value,
      enabled: enabled.value,
      base: active.value?.id ?? '',
      plan: enabled.value ? plan.value : active.value?.plan,
    }
  } else if (dialog.kind === 'version') {
    path += '/' + encodeURIComponent(dialog.item.id) + '/review'
    body = { decision: verifying.value }
  } else {
    path = 'runs/' + encodeURIComponent(dialog.item.id) + '/action'
    body = { action: dialog.action }
  }
  busy.value = true
  try {
    const result = await api<{ ok?: boolean; ids?: string[] }>('/api/market-schedule/' + path, {
      method: 'POST',
      body: JSON.stringify(batch ? body : { ...body, reason: reason.value.trim() }),
    })
    if (batch) {
      if (
        !Array.isArray(result?.ids) ||
        result.ids.length !== batch.length ||
        new Set(result.ids).size !== batch.length ||
        !result.ids.every((id) => typeof id === 'string' && /^[1-9]\d*$/.test(id))
      )
        throw new Error('未获得完整的申请回执')
      planIDs.value = result.ids
      ElMessage.success('计划已提交，等待逐户独立复核')
      return
    }
    if (result?.ok !== true) throw new Error('未获得有效回执')
    ElMessage.success(
      run ? '操作已受理，请核对批次状态' : item ? '复核已提交' : '计划已提交，等待独立复核',
    )
    emit('close', true)
  } catch (error) {
    issue.value = errorText(error)
    blocked.value = !(error instanceof ApiError && error.status === 400)
    if (!blocked.value) verifying.value = ''
  } finally {
    busy.value = false
  }
}
</script>

<template>
  <el-dialog
    :model-value="true"
    :title="title"
    width="min(740px,94vw)"
    top="5vh"
    :show-close="!busy"
    :close-on-click-modal="false"
    :close-on-press-escape="!busy"
    @close="emit('close', !!planIDs.length || blocked)"
  >
    <fieldset class="schedule-form" :disabled="busy">
      <p>
        <strong>{{
          batch
            ? batch[0].market + ' · ' + batch[0].contract + ' · ' + batch.length + ' 个账簿'
            : ledger
              ? ledger.market + ' · ' + ledger.stream
              : market.market
        }}</strong>
        · {{ run?.zone || item?.zone || market.zone }} · 市场当地时间 · 独立模拟
      </p>
      <template v-if="batch">
        <p v-if="planIDs.length" class="positive" role="status">
          已登记 {{ planIDs.length }} 个计划，须逐户独立复核。
        </p>
        <div class="scroll batch" tabindex="0">
          <table aria-label="批量调度计划">
            <thead>
              <tr>
                <th>账簿</th>
                <th>账户</th>
                <th class="numeric">分配本金</th>
                <template v-if="!editing"
                  ><th class="numeric">保证金 / 手</th>
                  <th class="numeric">开仓费 / 手</th>
                  <th v-if="planIDs.length">计划编号</th></template
                >
              </tr>
            </thead>
            <tbody>
              <tr v-for="(row, i) in batch" :key="row.stream">
                <td>{{ row.stream }}</td>
                <td>{{ row.account }}</td>
                <td class="numeric">{{ row.allocation }} {{ row.currency }}</td>
                <template v-if="!editing"
                  ><td class="numeric">{{ quotes[i].current.settlementMargin }}</td>
                  <td class="numeric">{{ quotes[i].current.openFee }}</td>
                  <td v-if="planIDs.length">#{{ planIDs[i] }}</td></template
                >
              </tr>
            </tbody>
          </table>
        </div>
      </template>
      <p v-else-if="ledger" class="muted">
        {{ ledger.account }} · {{ ledger.product }} / {{ ledger.contract }}　分配本金
        {{ ledger.allocation }} {{ ledger.currency }}
      </p>
      <div v-if="editing" class="context">
        <label
          >适用范围
          <select v-model="scope">
            <option v-for="(name, key) in scopes" :key="key" :value="key">{{ name }}</option>
          </select>
        </label>
        <label
          >{{ scope === 'daily' ? '起始交易日' : '指定交易日' }}
          <input v-model="day" type="date" />
        </label>
        <label
          >变更
          <select v-model="enabled">
            <option :value="true">启用</option>
            <option :value="false" :disabled="!active?.enabled">
              {{ scope === 'daily' ? '停用' : '取消例外' }}
            </option>
          </select>
        </label>
      </div>
      <p v-else-if="run">交易日 {{ day }} → {{ run.next || '不可用' }} · 计划 #{{ run.version }}</p>
      <p v-else>
        {{ scopes[scope] }} · {{ day }}{{ scope === 'daily' ? ' 起' : '' }} ·
        <strong>{{ enabled ? '启用' : scope === 'daily' ? '停用' : '取消例外' }}</strong>
      </p>
      <template v-if="!run">
        <p v-if="dialog.kind === 'new'" class="muted">
          {{ active ? '原计划 #' + active.id : '新增计划' }} · 已启动的批次沿用原计划。
        </p>
        <p v-if="scope === 'daily' && (editing || allowedNow)" class="warn">
          每日计划从起始交易日起适用。起始日前仍按当日适用的原版本执行。
        </p>
        <p v-else-if="scope === 'special' && (editing || allowedNow)" class="muted">
          指定日优先于每日计划，取消例外后按每日计划执行。
        </p>
      </template>
      <template v-if="enabled">
        <template v-if="editing">
          <label class="bind-check">
            <input type="checkbox" v-model="bound" :disabled="!!existingBinding || !!ledger" />
            绑定账户与合约
          </label>
          <template v-if="bound">
            <div class="context bind">
              <label v-if="!batch"
                >账户编号<input
                  v-model.trim="binding.account"
                  inputmode="numeric"
                  maxlength="18"
                  :disabled="!!existingBinding || !!ledger"
              /></label>
              <label
                >合约代码<input
                  v-model.trim="binding.contract"
                  maxlength="24"
                  @change="binding.contract = binding.contract.toUpperCase()"
                  :disabled="!!existingBinding || !!ledger"
              /></label>
              <label
                >首次模拟成交价<input
                  v-model.trim="binding.fillPrice"
                  maxlength="20"
                  inputmode="decimal"
                  :disabled="!!existingBinding"
              /></label>
            </div>
            <p class="muted">
              每个账簿每次模拟成交 1
              手，按常规、投机规则定价。开仓与平今按日内，平昨与结算保证金按隔夜。首次使用{{
                ledger ? '账簿分配本金' : '同币种资金簿可用资金'
              }}，后续沿用前次结算价。{{
                existingBinding ? '首批已启动，绑定已锁定。' : '核对申请时读取两日已审批的费率。'
              }}
            </p>
          </template>
          <p v-else class="warn">仅保存时点，需绑定账户、合约和已审批费率才可执行。</p>
        </template>
        <template v-else-if="batch">
          <p>逐户费率快照 · 展开核对当日与下一交易日的保证金及开平仓费率。</p>
          <TariffPanel v-for="(quote, i) in quotes" :key="batch[i].stream" :rates="quote" />
        </template>
        <template v-else-if="snapshot">
          <p>
            {{ run ? '批次费率' : item ? '计划费率' : '申请预览' }} · {{ snapshot.current.account }} ·
            {{ snapshot.current.contract }} · {{ snapshot.current.currency }}
          </p>
          <DailyStatement
            v-if="run?.statement"
            :statement="run.statement"
            :day="run.day"
            :published="run.steps.publish === 'done'"
            :currency="snapshot.current.currency"
          />
          <TariffPanel :rates="snapshot" :expanded="!run" />
        </template>
        <p v-else-if="item?.binding || run?.binding" class="warn">
          缺少与绑定信息匹配的两日费率快照，请核对基础资料。
        </p>
        <p v-else class="warn">仅保存时点，需绑定账户、合约和已审批费率才可执行。</p>
        <div v-if="editing" class="timings">
          <div v-for="key in points" :key="key" class="timing">
            <label :for="'point-' + key">{{ labels[key] }}</label>
            <select
              :id="'point-' + key"
              v-model="plan[key].mode"
              @change="Object.assign(plan[key], { clock: '', offset: 0 })"
            >
              <option value="manual">人工</option>
              <option value="timed">定时</option>
              <option v-if="key === 'publish'" value="immediate">立即</option>
            </select>
            <template v-if="plan[key].mode === 'timed'">
              <select v-model="plan[key].offset" :aria-label="labels[key] + '相对日期'">
                <option v-for="(name, i) in offsets" :key="name" :value="i - 1">{{ name }}</option>
              </select>
              <input v-model="plan[key].clock" type="time" :aria-label="labels[key] + '时间'" />
            </template>
          </div>
        </div>
        <dl v-else class="summary">
          <div v-for="key in points" :key="key">
            <dt>{{ labels[key] }}</dt>
            <dd>{{ display(plan[key]) }}</dd>
          </div>
        </dl>
        <p v-if="timed && allowedNow && !run" class="warn">
          相对日期按市场交易日的当地自然日计算。已过的定时时点可能在计划生效后立即执行。
        </p>
        <p
          v-if="!run || (dialog.kind === 'run' && dialog.action === 'approve')"
          :class="plan.publish.mode === 'immediate' ? 'warn' : 'muted'"
        >
          结算需独立复核，{{
            plan.publish.mode === 'immediate'
              ? '复核通过后立即上场。'
              : plan.publish.mode === 'timed'
                ? '通过且到期后上场。'
                : '通过后由另一位操作员人工上场。'
          }}
        </p>
      </template>
      <p v-else-if="editing || allowedNow" class="warn">
        {{ scope === 'daily' ? '将停用该市场的每日调度计划。' : '将取消该交易日的例外计划。' }}
      </p>
      <template v-if="item">
        <p>
          {{ versionStates[item.state] }} · {{ item.base ? '原计划 #' + item.base : '新增计划' }} ·
          申请人 {{ item.proposer }}　{{ item.reason }}
        </p>
        <p v-if="item.reviewer">复核人 {{ item.reviewer }}　{{ item.decisionReason }}</p>
        <p v-if="item.state === 'pending' && item.proposer === access.username" class="warn">
          不能复核本人的申请
        </p>
      </template>
      <template v-if="run">
        <p>
          申请人 {{ run.proposer }} · 结算执行人 {{ run.settler || '—' }} · 结算复核人
          {{ run.reviewer || '—' }}
        </p>
        <p v-if="run.activeVersion">交易端回执版本　{{ run.activeVersion }}</p>
        <p v-if="run.evidence">结算依据　{{ run.evidence }}</p>
        <p v-if="run.detail">{{ run.detail }}</p>
        <p v-if="dialog.kind === 'run' && dialog.action === 'resolve'" class="warn">
          此次仅查询原执行结果，不重发指令。
        </p>
      </template>
      <template v-if="allowedNow">
        <label v-if="!verifying"
          >{{ reasonLabel }}<input v-model="reason" maxlength="200" placeholder="必填，记入操作日志"
        /></label>
        <template v-else>
          <p>{{ reasonLabel }}　{{ reason }}</p>
          <strong class="warn"
            >{{
              verifying === 'approved'
                ? '通过计划'
                : verifying === 'rejected'
                  ? '驳回计划'
                  : dialog.kind === 'run'
                    ? labels[dialog.action]
                    : '提交计划申请'
            }}
            · 请核对市场、交易日和时点后确认。</strong
          >
        </template>
      </template>
      <p v-if="validation" class="warn" role="status">{{ validation }}</p>
      <p v-if="issue" role="alert" class="negative">
        {{ issue }}{{ blocked ? '。请关闭并刷新核对记录，勿重复提交。' : '' }}
      </p>
    </fieldset>
    <template #footer>
      <div class="buttons">
        <el-button :disabled="busy" @click="emit('close', !!planIDs.length || blocked)">{{
          !allowedNow || blocked ? '关闭' : '取消'
        }}</el-button>
        <template v-if="allowedNow && !blocked">
          <template v-if="verifying">
            <el-button :disabled="busy" @click="verifying = ''">返回修改</el-button>
            <el-button type="primary" :disabled="!valid" :loading="busy" @click="save"
              >确认提交</el-button
            >
          </template>
          <template v-else-if="item">
            <el-button :disabled="!valid" @click="verify('rejected')">驳回计划</el-button>
            <el-button
              type="primary"
              :disabled="!valid || (!!item.binding && !snapshot)"
              @click="verify('approved')"
              >通过计划</el-button
            >
          </template>
          <el-button
            v-else
            type="primary"
            :loading="busy"
            :disabled="!valid"
            @click="verify('submit')"
            >{{ run ? '核对操作' : '核对申请' }}</el-button
          >
        </template>
      </div>
    </template>
  </el-dialog>
</template>
<style scoped>
@import '../operations/table.css';
.batch {
  max-height: 25vh;
}
.batch th {
  position: sticky;
  top: 0;
}
.batch :is(th, td) {
  padding-inline: 8px;
  height: 31px;
}
.schedule-form {
  min-width: 0;
  border: 0;
  margin: 0;
  padding: 0;
  display: grid;
  gap: 12px;
  overflow-wrap: anywhere;
  font-size: 13px;
  color: var(--text);
}
.context,
.timing,
.summary {
  display: grid;
  gap: 8px;
  align-items: center;
}
.context {
  grid-template-columns: 1fr 1.5fr 1fr;
}
label {
  display: grid;
  gap: 4px;
  min-width: 0;
}
select,
input {
  width: 100%;
  min-width: 0;
  min-height: 35px;
  border: 1px solid #d9e1ec;
  border-radius: 7px;
  padding: 0 8px;
  background: var(--paper);
  color: var(--ink);
}
.bind-check {
  display: flex;
  align-items: center;
  gap: 8px;
  cursor: pointer;
  font-weight: 600;
}
.bind-check input {
  width: 16px;
  min-height: 16px;
  accent-color: var(--accent);
}
.context.bind {
  grid-template-columns: 1.3fr 1fr 1fr;
}
.timing {
  grid-template-columns: 1.2fr 1fr 1fr 1.2fr;
  padding: 7px 0;
  border-top: 1px solid var(--line);
}
.timing:last-child {
  border-bottom: 1px solid var(--line);
}
.summary {
  margin: 0;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  padding: 10px;
  background: var(--soft);
  border-radius: 7px;
}
.summary dd {
  margin: 4px 0 0;
  color: var(--ink);
  font-weight: 600;
}
.buttons {
  display: flex;
  flex-wrap: wrap;
  justify-content: flex-end;
  gap: 8px;
}
.buttons .el-button {
  margin: 0;
}
@media (max-width: 540px) {
  .context,
  .context.bind,
  .timing,
  .summary {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
  .context label:nth-child(2) {
    grid-column: span 2;
    grid-row: 2;
  }
}
</style>
