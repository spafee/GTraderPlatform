<script setup lang="ts">
import { computed, reactive, shallowRef } from 'vue'
import { ElMessage } from 'element-plus'
import { api, ApiError, errorText } from '../api'
import { timestamp } from '../format'
import { useSession } from '../session'
import {
  actions,
  states,
  scopeOf,
  summarize,
  observed,
  type Snapshot,
  type Metric,
  type RiskCase,
  type RiskAction,
} from './model'
import EvidenceTable from './EvidenceTable.vue'
const props = defineProps<{ tradeDay?: string; current: Snapshot; metric?: Metric; item?: RiskCase }>()
const emit = defineEmits<{ close: [saved: boolean] }>()
const session = useSession()
const basis = props.item?.observation ?? props.current
const metric = props.metric ?? basis.metrics.find((m) => m.key === props.item?.metric)
const action = reactive<RiskAction>({
  kind: props.metric ? 'limit' : 'warning',
  metric: metric?.key ?? '',
  version: metric?.version ?? 0,
  threshold: metric?.limit ?? '',
  contract: '',
  side: '',
  lots: 0,
})
const request = computed(() => props.item ?? action)
const index = shallowRef(0)
const canLiquidate =
  session.can('risk.liquidate') && basis.scope === 'account' && basis.positions.length > 0
const canReview = computed(
  () =>
    props.item?.state === 'pending' &&
    session.can('review') &&
    props.item.proposer !== session.user?.username &&
    (props.item.kind !== 'liquidate' || session.can('risk.liquidate')),
)
const stale = props.item?.state === 'pending' && basis.revision !== props.current.revision
const reason = shallowRef(''),
  decision = shallowRef(''),
  issue = shallowRef(''),
  confirmation = shallowRef('')
const busy = shallowRef(false),
  blocked = shallowRef(false)
const desk = computed(() => request.value.kind.startsWith('desk'))
const canDesk =
  basis.source === 'simulation' &&
  basis.day === props.tradeDay &&
  basis.members.length > 0 &&
  basis.members.length <= 200
const strong = computed(
  () => (desk.value || request.value.kind === 'liquidate') && decision.value !== 'rejected',
)
function check(next: string) {
  if (!reason.value.trim()) return
  issue.value = ''
  if (action.kind === 'deskLoss') {
    if (
      !/^(0|[1-9][0-9]{0,19})(\.[0-9]{1,8})?$/.test(action.threshold) ||
      !/[1-9]/.test(action.threshold)
    ) {
      issue.value = '请输入正数亏损限额'
      return
    }
  } else if (action.kind !== 'limit') action.threshold = ''
  if (action.kind !== 'deskResume') delete action.restore
  else if (!/^[1-9][0-9]{0,18}$/.test(action.restore ?? '')) {
    issue.value = '请输入要解除的原限制编号'
    return
  }
  if (action.kind === 'liquidate') {
    const position = basis.positions[index.value]
    if (
      !canLiquidate ||
      !position ||
      !Number.isInteger(action.lots) ||
      action.lots < 1 ||
      action.lots > Number(position.lots)
    ) {
      issue.value = '请指定本账户观察到的有效持仓及手数'
      return
    }
    action.contract = position.contract
    action.side = position.side
  } else {
    action.contract = ''
    action.side = ''
    action.lots = 0
  }
  if (
    action.kind === 'limit' &&
    (!action.threshold.trim() || action.threshold.trim() === metric?.limit)
  ) {
    issue.value = '请填写新的观察限额'
    return
  }
  confirmation.value = ''
  decision.value = next
}
async function save() {
  if (
    busy.value ||
    blocked.value ||
    !decision.value ||
    (strong.value && confirmation.value !== basis.target)
  )
    return
  busy.value = true
  issue.value = ''
  const url = '/api/risk/cases' + (props.item ? '/' + props.item.id + '/review' : '')
  const body = {
    ...scopeOf(basis),
    reason: reason.value.trim(),
    ...(props.item ? { decision: decision.value } : { ...action, revision: basis.revision }),
  }
  try {
    await api(url, { method: 'POST', body: JSON.stringify(body) })
    ElMessage.success(props.item ? '已记录复核结果' : '风险申请已提交复核')
    emit('close', true)
  } catch (e) {
    issue.value = errorText(e)
    blocked.value = !(e instanceof ApiError && e.status === 400)
    if (!blocked.value) decision.value = ''
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    width="min(705px,94vw)"
    :title="item ? '风险申请 #' + item.id : metric ? '设置观察限额' : '提出风险处置申请'"
    :show-close="!busy"
    :close-on-press-escape="!busy"
    :close-on-click-modal="false"
    @close="emit('close', false)"
  >
    <div class="risk-panel">
      <EvidenceTable :snapshot="basis" />
      <template v-if="item">
        <p>
          <strong>{{ actions[item.kind] }}　{{ summarize(basis, item) }}</strong
          >　{{ states[item.state] }}
        </p>
        <p class="spaced">
          申请人 {{ item.proposer }} · {{ timestamp(item.proposedAt) }}（北京）　{{ item.reason }}
        </p>
        <p v-if="item.reviewedAt" class="spaced">
          复核人 {{ item.reviewer }} · {{ timestamp(item.reviewedAt) }}（北京）　{{
            item.decisionReason
          }}
        </p>
        <details v-if="item.desk?.length" class="spaced" open>
          <summary>模拟交易首次核验 · 北京时间</summary>
          <p v-for="c in item.desk" :key="c.account">
            {{ c.account }} ·
            {{
              c.result === 'blocked'
                ? '拦截'
                : c.result === 'checked'
                  ? '本条未拦截'
                  : c.result === 'restored'
                    ? '已核验解除'
                    : c.releasedBy
                      ? '无核验记录'
                      : '待逐单核验'
            }}
            <span v-if="c.at"
              >{{ timestamp(c.at) }} · {{ c.trader }} · {{ c.request }} 第 {{ c.line }} 行</span
            >
            <span v-if="c.releasedBy"> · 已由 #{{ c.releasedBy }} 解除</span>
          </p>
        </details>
        <details class="spaced">
          <summary>申请时的指标快照</summary>
          <div class="scroll metrics">
            <table>
              <thead>
                <tr>
                  <th>指标</th>
                  <th>观察值</th>
                  <th>当时限额</th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="m in basis.metrics" :key="m.key">
                  <td>{{ m.label }}</td>
                  <td>{{ m.value ? observed(m) : m.missing }}</td>
                  <td>{{ m.limit || '—' }}</td>
                </tr>
              </tbody>
            </table>
          </div>
        </details>
        <p v-if="stale" class="warn spaced">观察依据已变化。旧申请只能驳回，请重新核对。</p>
        <p v-if="item.state === 'pending' && !canReview" class="muted spaced">
          {{
            item.proposer === session.user?.username
              ? '不能复核本人的申请。'
              : '仅有独立授权的复核岗可以处理。'
          }}
        </p>
      </template>
      <div v-if="!decision && !item">
        <template v-if="metric">
          <p class="spaced">
            <strong>{{ metric.label }}</strong>　当前 {{ observed(metric) }} · 原限额
            {{ metric.limit || '未设置' }} · 拟提交 v{{ metric.version + 1 }}
          </p>
          <label
            >{{ metric.min ? '下限' : '上限' }}（{{ metric.unit }}）<input
              v-model.trim="action.threshold"
              class="field"
              inputmode="decimal"
              maxlength="30"
          /></label>
        </template>
        <template v-else>
          <label
            >处置动作<select v-model="action.kind" class="field">
              <template v-for="(label, k) in actions" :key="k"
                ><option
                  v-if="
                    k !== 'limit' &&
                    (!k.startsWith('desk') || canDesk) &&
                    (k !== 'liquidate' || canLiquidate)
                  "
                  :value="k"
                >
                  {{ label }}
                </option></template
              >
            </select></label
          >
          <label v-if="action.kind === 'deskLoss'"
            >每户亏损限额（{{ basis.currency }}）<input
              v-model.trim="action.threshold"
              inputmode="decimal"
              class="field"
              maxlength="29"
              placeholder="输入正数"
          /></label>
          <label v-if="action.kind === 'deskResume'"
            >原限制编号<input
              v-model.trim="action.restore"
              class="field"
              maxlength="19"
              placeholder="输入编号，不含 #"
          /></label>
          <div v-if="action.kind === 'liquidate'" class="criteria spaced">
            <label
              >样本持仓<select v-model="index" class="field">
                <option v-for="(p, i) in basis.positions" :key="i" :value="i">
                  {{ p.contract }} · {{ p.side }} · {{ p.lots }} 手
                </option>
              </select></label
            >
            <label
              >建议手数<input
                v-model.number="action.lots"
                class="field"
                type="number"
                min="1"
                :max="basis.positions[index]?.lots"
            /></label>
          </div>
          <p v-else-if="!canLiquidate" class="muted spaced">
            强平建议需要专项授权，且仅支持有持仓投影的单账户。
          </p>
        </template>
      </div>
      <label v-if="!decision && (!item || canReview)" class="spaced"
        >{{ item ? '复核意见' : '申请原因' }}<input v-model="reason" class="field" maxlength="200"
      /></label>
      <template v-if="decision">
        <div class="box spaced">
          <strong>{{
            decision === 'submit'
              ? '提交独立复核'
              : decision === 'approved'
                ? '通过管理复核'
                : '驳回申请'
          }}</strong>　{{ summarize(basis, request) }}
          <p>{{ reason }}</p>
        </div>
        <label v-if="strong" class="spaced"
          >输入{{ desk ? '范围标识' : '账户编号' }} {{ basis.target }} 确认{{
            desk ? '模拟交易变更' : '强平建议'
          }}<input
            v-model.trim="confirmation"
            class="field"
            autocomplete="off"
            :disabled="busy || blocked"
        /></label>
      </template>
      <p class="warn spaced">
        <span v-if="request.kind === 'deskLoss'"
          >各账户分别计算。请求受理前，累计平仓盈亏加结算盯市盈亏再扣成交手续费，净亏损达到限额时禁止开仓，低于限额后自动恢复本条开仓许可。未计实时浮盈亏和未成交费用。同一请求内各行共用受理前快照。</span
        >
        <template v-if="desk"
          >仅限当日、所选币种和复核时的成员。通过后模拟交易服务逐笔检查新委托，原委托仍可成交和撤余。解除仅针对指定编号。正式平台发布冻结。</template
        ><template v-else
          >平台发布冻结，尚无执行回执。管理复核只记录建议，观察限额仅供本页比较，不触发交易或解除未决冻结。</template
        >
      </p>
      <p v-if="issue" role="alert" class="negative">{{ issue }}</p>
      <div class="strip foot">
        <el-button :disabled="busy" @click="emit('close', false)">{{
          blocked ? '关闭并刷新' : '关闭'
        }}</el-button>
        <template v-if="!blocked">
          <template v-if="decision">
            <el-button :disabled="busy" @click="decision = ''">返回修改</el-button>
            <el-button
              :disabled="strong && confirmation !== basis.target"
              type="primary"
              :loading="busy"
              @click="save"
              >确认提交</el-button
            >
          </template>
          <el-button v-else-if="!item" type="primary" :disabled="!reason.trim()" @click="check('submit')"
            >核对申请</el-button
          >
          <template v-else-if="canReview">
            <el-button :disabled="!reason.trim()" @click="check('rejected')">驳回</el-button>
            <el-button :disabled="!reason.trim() || stale" type="primary" @click="check('approved')"
              >通过管理复核</el-button
            >
          </template>
        </template>
      </div>
    </div>
  </el-dialog>
</template>
<style scoped>
.metrics {
  max-height: 28vh;
}
</style>
