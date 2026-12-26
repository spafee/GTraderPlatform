<script setup lang="ts">
import { computed, onBeforeUnmount, shallowRef, watch } from 'vue'
import { ElMessage } from 'element-plus'
import { api, ApiError, errorText } from '../api'
import { useRead } from '../useRead'
import { decimalLabel } from './ledger'
import { marketTime } from './marketTime'
import type { Run } from './schedule'
import RevisionChanges from './RevisionChanges.vue'
import {
  actionsFor,
  adjustedLots,
  changeLabel,
  validAdjustment,
  revisionActions,
  revisionEndpoint,
  revisionScopes,
  revisionStates,
  sameBook,
  sameTarget,
  targetOf,
  timedDue,
  validMark,
  validRows,
  type Action,
  type Context,
  type Revision,
  type RevisionBook,
  type RevisionInput,
  type Rights,
  type Scope,
} from './revision'

const props = defineProps<{
  context: Context
  physicalMarket?: string
  zone: string
  book: RevisionBook
  rights: Rights
  runs: Run[]
}>()
const emit = defineEmits<{ close: [] }>()
const { context, zone } = props
const { market } = props.book
const source = 'current' in context ? context.current : undefined
const item = 'item' in context ? context.item : undefined
const id = shallowRef(item?.id ?? '')
const scope = shallowRef<Scope>('account')
const target = computed(() => (source ? targetOf(scope.value, market, source) : ''))
const mark = shallowRef('')
const adjustment = shallowRef('')
const adjusted = computed(() => source && adjustedLots(source.statement.closingLots, adjustment.value))
const rates = shallowRef(false)
const reason = shallowRef('')
const note = shallowRef('')
const mode = shallowRef<'manual' | 'timed'>('manual')
const when = shallowRef('')
const due = computed(() => (mode.value === 'timed' ? timedDue(when.value) : ''))
const writing = shallowRef(false)
const blocked = shallowRef(false)
const issue = shallowRef('')
const decision = shallowRef<Action>()
const local = marketTime(zone)
const request = shallowRef<RevisionInput | undefined>(item)
const requestURL = computed(() =>
  id.value ? revisionEndpoint + '/' + encodeURIComponent(id.value) : '',
)
const { data, error, refresh } = useRead<Revision>(requestURL, true)
const job = computed(() => {
  const r = data.value,
    expected = request.value
  if (
    !r ||
    !expected ||
    r.id !== id.value ||
    r.market !== market ||
    !sameTarget(r, expected) ||
    r.proposer !== (item?.proposer ?? props.rights.user) ||
    !Object.hasOwn(revisionStates, r.state)
  )
    return
  return r
})
const rows = computed(() => {
  const r = job.value
  if (!r || !request.value || !validRows(r, request.value)) return
  const initial = r.rows![0].before
  if (source && (!sameBook(initial, source) || initial.version !== source.version)) return
  return r.rows
})
const loadError = computed(() => {
  if (error.value) return error.value
  if (data.value && !job.value) return '返回的更正任务与所选记录不符'
  if (
    job.value &&
    !rows.value &&
    !['computing', 'failed', 'cancelled', 'stale'].includes(job.value.state)
  )
    return '重算依据或逐日差额不完整，请关闭并核对更正记录'
  return ''
})
let timer: ReturnType<typeof setTimeout> | undefined
// A delayed preview stays in the background. Reads only ever query its existing ID.
watch(job, (r) => {
  clearTimeout(timer)
  if (r && ['computing', 'queued', 'running'].includes(r.state)) {
    timer = setTimeout(() => {
      if (!writing.value && !decision.value && !blocked.value) refresh()
    }, 1800)
  }
})
onBeforeUnmount(() => clearTimeout(timer))
const actions = computed(() => {
  const r = job.value
  if (!r || blocked.value || loadError.value) return []
  return actionsFor(r, props.rights, props.runs).filter(
    (a) => a === 'cancel' || a === 'reject' || a === 'resolve' || !!rows.value,
  )
})
const formIssue = computed(() => {
  if (!source || id.value) return ''
  if (!target.value) return '缺少所选范围的核对依据'
  if (!validAdjustment(adjustment.value))
    return '调整量请填整数，增仓填正数，减仓填负数，绝对值最多十亿手'
  if (!adjusted.value) return '调整后结存应在 0 到十亿手之间'
  if (!mark.value && !rates.value && (!adjustment.value || adjustment.value === '0'))
    return '请更正结算价、调整结存或重选起始日已批准费率'
  if (mark.value && !validMark(mark.value)) return '结算价应为正数，最多 8 位小数'
  return ''
})
const canPreview = computed(
  () =>
    props.rights.correct &&
    !!source &&
    !id.value &&
    !!reason.value.trim() &&
    !blocked.value &&
    !formIssue.value,
)
const confirming = computed(() =>
  decision.value && actions.value.includes(decision.value) ? decision.value : undefined,
)
function choose(action: Action) {
  if (!actions.value.includes(action) || writing.value) return
  issue.value = ''
  if (!note.value.trim()) {
    issue.value = '请填写操作意见'
    return
  }
  if (action === 'publish' && mode.value === 'timed' && !due.value) {
    issue.value = '请填写定时上场时间'
    return
  }
  decision.value = action
}
async function post(path: string, body: object) {
  writing.value = true
  issue.value = ''
  try {
    const reply = await api<{ id?: string; ok?: boolean }>(revisionEndpoint + path, {
      method: 'POST',
      body: JSON.stringify(body),
    })
    if (path === '/preview') {
      if (typeof reply?.id !== 'string' || !/^[1-9]\d*$/.test(reply.id))
        throw new Error('未获得有效重算编号')
      id.value = reply.id
    } else {
      if (reply?.ok !== true) throw new Error('未获得操作受理回执')
      ElMessage.success('操作已受理，请按更正编号核对最新状态')
      emit('close')
    }
  } catch (e) {
    issue.value = errorText(e)
    blocked.value = !(e instanceof ApiError && e.status === 400)
    decision.value = undefined
  } finally {
    writing.value = false
  }
}
async function preview() {
  if (!canPreview.value || writing.value || !source) return
  request.value = {
    market,
    day: source.day,
    scope: scope.value,
    target: target.value,
    mark: mark.value,
    ...(adjustment.value && adjustment.value !== '0' ? { adjustment: adjustment.value } : {}),
    rates: rates.value,
    reason: reason.value.trim(),
  }
  await post('/preview', request.value)
}
async function confirm() {
  const action = confirming.value
  if (!action || !id.value || writing.value || !note.value.trim()) return
  await post('/' + encodeURIComponent(id.value) + '/action', {
    action,
    reason: note.value.trim(),
    ...(action === 'publish' ? { mode: mode.value, ...(due.value ? { due: due.value } : {}) } : {}),
  })
}
</script>
<template>
  <el-dialog
    :title="id ? '结算更正 #' + id : '申请结算更正'"
    :model-value="true"
    width="min(825px,96vw)"
    top="5vh"
    :style="{ display: 'flex', flexDirection: 'column', overflow: 'hidden' }"
    :body-style="{ overflowY: 'auto', minWidth: 0 }"
    :show-close="!writing"
    :close-on-click-modal="false"
    :close-on-press-escape="!writing"
    @close="emit('close')"
  >
    <fieldset class="form" :disabled="writing || blocked">
      <template v-if="!id && source">
        <p>
          <strong
            >{{ physicalMarket ? physicalMarket + ' · ' + market : market }} · {{ source.day }} · V{{
              source.version
            }}</strong
          >　{{ source.account }} · {{ source.contract }} · {{ source.currency }}
        </p>
        <p>原结算价 {{ decimalLabel(source.mark) }}　费率版本 {{ source.rateVersion }}</p>
        <p class="hint">
          以所选结算日为起点，按原始成交追溯至最近已结算日。范围仅限本账簿内的账户与合约。重算预览不改变交易账簿。
        </p>
        <div class="pair">
          <label
            >更正范围<select v-model="scope" class="entry">
              <option
                v-for="(title, key) in revisionScopes"
                :key="key"
                :value="key"
                :disabled="!targetOf(key, market, source)"
              >
                {{ title }} · {{ targetOf(key, market, source) || '不可用' }}
              </option>
            </select></label
          >
          <label
            >更正结算价<input
              v-model.trim="mark"
              class="entry"
              autocomplete="off"
              inputmode="decimal"
              placeholder="留空沿用原值"
          /></label>
        </div>
        <div class="pair">
          <label
            >起始日持仓调整量（手）<input
              class="entry"
              type="text"
              autocomplete="off"
              v-model.trim="adjustment"
              placeholder="增仓填 2，减仓填 -2，留空不变"
              maxlength="12"
          /></label>
          <p class="hint">
            起始日结存　{{ decimalLabel(source.statement.closingLots) }} →
            {{ decimalLabel(adjusted) }} 手
          </p>
        </div>
        <p v-if="adjustment && adjustment !== '0'" class="warn">
          调整按结算价入账，单独记录手数，不产生当日成交、手续费或盈亏。保证金和后续盈亏将重算，原平今、平昨成交保持不变。
        </p>
        <label class="check"
          ><input type="checkbox" v-model="rates" />重选起始日已批准的保证金和手续费规则</label
        >
        <p class="muted">后续日期沿用各自的历史费率和成交价，逐日重算期初、盈亏与结存。</p>
        <label
          >更正原因<input
            v-model="reason"
            class="entry"
            maxlength="200"
            placeholder="填写发现的问题与核对依据"
        /></label>
        <p class="warn" v-if="formIssue" role="status">{{ formIssue }}</p>
      </template>
      <template v-else-if="job">
        <div class="toolbar">
          <strong
            >{{ physicalMarket ? physicalMarket + ' · ' + market : market }} · {{ job.day
            }}<template v-if="job.through && job.through !== job.day">
              至 {{ job.through }}</template
            ></strong
          >
          <b :class="{ warn: job.state !== 'applied', positive: job.state === 'applied' }">{{
            revisionStates[job.state]
          }}</b>
          <span>{{ revisionScopes[job.scope] }} · {{ job.target }}</span>
          <span v-if="rows"
            >{{ rows[0].before.account }} · {{ rows[0].before.contract }} ·
            {{ rows.length }} 个结算日</span
          >
        </div>
        <p>
          更正价 {{ job.mark ? decimalLabel(job.mark) : '沿用原值' }}　{{
            job.rates ? '重选起始日已批准费率' : '保留原费率'
          }}　申请人 {{ job.proposer }}
        </p>
        <p v-if="job.adjustment && job.adjustment !== '0'" class="warn">
          起始日持仓调整 {{ changeLabel(job.adjustment) }} 手，按结算价入账。请核对逐日结存与保证金变化。
        </p>
        <p>申请原因　{{ job.reason }}</p>
        <p v-if="job.reviewer || job.operator">
          复核人 {{ job.reviewer || '—' }}　上场人 {{ job.operator || '—' }}　{{
            job.mode === 'timed' ? '定时 ' + local(job.due) : job.mode === 'manual' ? '人工上场' : ''
          }}
        </p>
        <p v-if="job.state === 'applied'" class="hint">
          市场更正序号 {{ job.revision }} · {{ local(job.confirmed) }}<br />
          回执交易日 {{ job.activeDay || '不可用' }}　成交 {{ job.fills || '不可用' }} 笔　交易端风险可用
          {{ decimalLabel(job.available) }} {{ rows?.at(-1)?.after.currency }}
        </p>
        <p v-if="job.nonce" class="muted">
          执行登记号 {{ job.nonce }}<span v-if="job.lookupBy">　查证人 {{ job.lookupBy }}</span>
        </p>
        <p v-if="job.detail" class="warn">{{ job.detail }}</p>
        <p v-if="job.state === 'computing'" role="status">
          后台正在逐日重算，可关闭后从更正记录查看进度。
        </p>
        <p v-if="job.prepared" class="hint">
          本次更正包含末日尚未上场的结算单，须由更正申请人、原计划申请人和原结算执行人以外的操作员复核。
        </p>
        <p v-if="job.state === 'frozen'" class="warn">上场结果未知，仅可查证原回执，不可重发。</p>
        <p v-else-if="job.state === 'pending' && job.proposer === rights.user" class="warn">
          不能复核本人提交的更正。
        </p>
        <p v-else-if="job.state === 'approved' && !actions.includes('publish')" class="warn">
          请由申请人、复核人以外且有上场权限的主管安排上场。
        </p>
        <RevisionChanges v-if="rows" :rows="rows" />
        <template v-if="actions.length && !confirming">
          <div v-if="actions.includes('publish')" class="pair">
            <label
              >更正上场方式<select v-model="mode" class="entry">
                <option value="manual">人工上场</option>
                <option value="timed">定时上场</option>
              </select></label
            >
            <label v-if="mode === 'timed'"
              >定时上场时间（北京）<input type="datetime-local" class="entry" v-model="when"
            /></label>
          </div>
          <p v-if="mode === 'timed' && due" class="muted">市场时间 {{ zone }} · {{ local(due) }}</p>
          <label
            >操作意见<input
              class="entry"
              v-model="note"
              maxlength="200"
              placeholder="请核对追溯区间及差额后填写"
          /></label>
        </template>
        <div v-if="confirming" class="hint">
          <strong
            >{{ revisionActions[confirming] }} · {{ market }} · #{{ job.id }} · {{ job.day }} 至
            {{ job.through }}</strong
          >
          <p v-if="rows && job.adjustment && job.adjustment !== '0'">
            {{ rows[0].before.account }} · {{ rows[0].before.contract }}　起始日持仓调整
            {{ changeLabel(job.adjustment) }} 手　末日结存
            {{ decimalLabel(rows.at(-1)?.after.statement.closingLots) }} 手
          </p>
          <p v-if="confirming === 'publish'">
            {{
              mode === 'manual'
                ? '人工上场，提交后进入执行队列。'
                : '定时上场，北京时间 ' + when.replace('T', ' ') + '，市场当地时间 ' + local(due) + '。'
            }}
            仅回执确认后生效。
          </p>
          <p v-if="confirming === 'resolve'">只查询本次执行登记对应的回执，不重发上场指令。</p>
          <p v-if="confirming === 'cancel'">仅撤回未开始执行的更正，保留历史记录及原账簿。</p>
          <p>操作意见　{{ note }}</p>
        </div>
      </template>
      <p v-else-if="!loadError" role="status">正在读取更正记录…</p>
      <p v-if="loadError" class="negative" role="alert">{{ loadError }}</p>
      <p v-if="issue" role="alert" class="negative">
        {{ issue }}{{ blocked ? '。请关闭并核对更正记录，勿重复提交。' : '' }}
      </p>
    </fieldset>
    <template #footer>
      <div class="toolbar end">
        <el-button :disabled="writing" @click="emit('close')">关闭</el-button>
        <el-button
          v-if="!id && !blocked"
          type="primary"
          :disabled="!canPreview"
          :loading="writing"
          @click="preview"
          >追溯重算</el-button
        >
        <template v-else-if="confirming">
          <el-button :disabled="writing" @click="decision = undefined">返回核对</el-button>
          <el-button type="primary" :loading="writing" @click="confirm">确认提交</el-button>
        </template>
        <template v-else>
          <el-button
            v-for="key in actions"
            :key="key"
            :type="key === 'cancel' || key === 'reject' ? 'default' : 'primary'"
            :disabled="!note.trim() || writing || (key === 'publish' && mode === 'timed' && !due)"
            @click="choose(key)"
            >{{ revisionActions[key] }}</el-button
          >
        </template>
      </div>
    </template>
  </el-dialog>
</template>
<style scoped>
.form {
  display: grid;
  gap: 10px;
  border: 0;
  margin: 0;
  padding: 0;
  min-width: 0;
  overflow-wrap: anywhere;
  color: var(--text);
  font-size: 13px;
}
strong {
  color: var(--ink);
}
label {
  display: grid;
  gap: 4px;
  min-width: 0;
}
.check {
  display: flex;
  gap: 7px;
  align-items: center;
  cursor: pointer;
}
.check input {
  accent-color: var(--accent);
}
.pair {
  display: grid;
  grid-template-columns: 1fr 1fr;
  gap: 10px;
}
.entry {
  border: 1px solid var(--el-border-color);
  color: var(--ink);
  height: 36px;
  padding: 0 8px;
  min-width: 0;
  width: 100%;
  background: var(--paper);
  border-radius: 7px;
}
.hint {
  border-radius: 8px;
  padding: 10px 12px;
  background: var(--soft);
  line-height: 1.6;
}
@media (max-width: 530px) {
  .pair {
    grid-template-columns: 1fr;
  }
  .toolbar {
    gap: 6px;
  }
}
</style>
