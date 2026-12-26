<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { ElMessage } from 'element-plus'
import { api, ApiError, errorText } from '../api'
import { decimalLabel } from './ledger'
import { parseAllocations, portfolioEndpoint, priceRevisions, streamID, type Ledger } from './portfolio'
const props = defineProps<{ rows: Ledger[] }>()
const emit = defineEmits<{ close: [reload: boolean] }>()
const changing = props.rows.length > 0
const lines = shallowRef('')
const reason = shallowRef('')
const mark = shallowRef('')
const verifying = shallowRef(false)
const busy = shallowRef(false)
const issue = shallowRef('')
const blocked = shallowRef(false)
const ids = shallowRef<string[]>([])
const bindings = computed(() => parseAllocations(lines.value))
const edits = computed(() => priceRevisions(props.rows, mark.value, reason.value))
const allowed = computed(
  () =>
    !busy.value &&
    !blocked.value &&
    !!reason.value.trim() &&
    (changing ? edits.value.length > 0 : !bindings.value.issue),
)
function verify() {
  if (!allowed.value) return
  issue.value = ''
  verifying.value = true
}
function close() {
  if (!busy.value) emit('close', !!ids.value.length || blocked.value)
}
async function submit() {
  if (!verifying.value || !allowed.value || ids.value.length) return
  busy.value = true
  issue.value = ''
  const body = changing
    ? { items: edits.value }
    : { items: bindings.value.items, reason: reason.value.trim() }
  try {
    const result = await api<{ streams?: string[]; ids?: string[] }>(
      portfolioEndpoint + (changing ? '/revisions' : ''),
      { method: 'POST', body: JSON.stringify(body) },
    )
    const receipt = changing ? result?.ids : result?.streams
    if (
      !Array.isArray(receipt) ||
      receipt.length !== body.items.length ||
      new Set(receipt).size !== receipt.length ||
      !receipt.every((value) =>
        changing ? typeof value === 'string' && /^[1-9]\d*$/.test(value) : streamID(value),
      )
    )
      throw new Error('回执编号不完整')
    ids.value = receipt
    ElMessage.success(changing ? '追溯重算已受理，请按编号核对各账簿' : '账簿已登记，可分别申请调度计划')
  } catch (e) {
    issue.value = errorText(e)
    blocked.value = !(e instanceof ApiError && [400, 409].includes(e.status))
    if (!blocked.value) verifying.value = false
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    :title="changing ? '批量更正结算价' : '登记组合账簿'"
    width="min(765px,96vw)"
    top="5vh"
    :close-on-click-modal="false"
    :show-close="!busy"
    :close-on-press-escape="!busy"
    @close="close"
  >
    <fieldset class="form" :disabled="busy || blocked">
      <template v-if="changing">
        <p>
          <strong>{{ rows[0].market }} · {{ rows[0].contract }} · {{ rows[0].day }}</strong
          >　{{ rows.length }} 个已选账簿
        </p>
        <p class="hint">
          仅按新结算价追溯重算。持仓手数、原成交和各日费率保持不变。每个账簿均需分别提交、复核和上场。
        </p>
        <label v-if="!verifying"
          >新结算价<input
            v-model.trim="mark"
            maxlength="20"
            inputmode="decimal"
            placeholder="正数，最多 8 位小数"
        /></label>
        <p v-else>
          统一更正为 <strong>{{ decimalLabel(mark) }}</strong>
        </p>
      </template>
      <template v-else-if="!verifying">
        <p class="hint">
          请按市场、账户、合约、分配本金的顺序粘贴，每行一个账簿，可用逗号、空格或制表符分隔，最多 200
          行。请保留账户前导零，金额不加千位分隔符。
        </p>
        <label
          >账簿清单<textarea
            rows="6"
            v-model="lines"
            spellcheck="false"
            placeholder="SHFE 8001001 AG2703 100000.00&#10;SHFE 8001001 AG2706 50000.00"
          />
        </label>
        <p v-if="lines && bindings.issue" class="warn" role="status">{{ bindings.issue }}</p>
      </template>
      <p v-else-if="!ids.length" class="warn">
        确认登记
        {{ bindings.items.length }}
        个账簿。分配本金占用相应账户的同币种模拟额度，登记后需要另行申请调度计划。
      </p>
      <p v-if="ids.length" class="positive" role="status">
        {{
          changing
            ? '已受理。可在各账簿的更正记录中按编号查看计算进度。'
            : '已登记。请按账簿编号核对分配本金。'
        }}
      </p>
      <div v-if="changing || verifying" class="scroll" tabindex="0">
        <table v-if="changing" aria-label="批量改价范围">
          <thead>
            <tr>
              <th>账簿</th>
              <th>账户</th>
              <th>版本</th>
              <th class="numeric">结存（手）</th>
              <th v-if="ids.length">更正编号</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="(row, i) in rows" :key="row.stream">
              <td>{{ row.stream }}</td>
              <td>{{ row.account }}</td>
              <td>V{{ row.version }}</td>
              <td class="numeric">{{ decimalLabel(row.position) }}</td>
              <td v-if="ids.length">#{{ ids[i] }}</td>
            </tr>
          </tbody>
        </table>
        <table v-else aria-label="账簿登记清单">
          <thead>
            <tr>
              <th>市场</th>
              <th>账户</th>
              <th>合约</th>
              <th class="numeric">分配本金</th>
              <th v-if="ids.length">账簿编号</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="(row, i) in bindings.items" :key="i">
              <td>{{ row.market }}</td>
              <td>{{ row.account }}</td>
              <td>{{ row.contract }}</td>
              <td class="numeric">{{ decimalLabel(row.allocation) }}</td>
              <td v-if="ids.length">{{ ids[i] }}</td>
            </tr>
          </tbody>
        </table>
      </div>
      <label v-if="!verifying"
        >{{ changing ? '更正' : '登记' }}原因<input
          v-model="reason"
          maxlength="200"
          placeholder="请填写依据，记入操作日志"
      /></label>
      <p v-else>原因　{{ reason }}</p>
      <p v-if="issue" role="alert" class="negative">
        {{ issue }}{{ blocked ? '。请关闭并核对原记录，勿重复提交。' : '' }}
      </p>
    </fieldset>
    <template #footer>
      <div class="toolbar end">
        <el-button :disabled="busy" @click="close">{{
          ids.length || blocked ? '关闭' : '取消'
        }}</el-button>
        <template v-if="!ids.length && !blocked">
          <template v-if="verifying">
            <el-button :disabled="busy" @click="verifying = false">返回修改</el-button>
            <el-button type="primary" :loading="busy" :disabled="!allowed" @click="submit">{{
              changing ? '确认追溯重算' : '确认登记'
            }}</el-button>
          </template>
          <el-button v-else type="primary" :disabled="!allowed" @click="verify">{{
            changing ? '核对改价' : '核对清单'
          }}</el-button>
        </template>
      </div>
    </template>
  </el-dialog>
</template>
<style scoped>
@import '../operations/table.css';
.form {
  display: grid;
  min-width: 0;
  gap: 12px;
  margin: 0;
  padding: 0;
  border: 0;
  overflow-wrap: anywhere;
  color: var(--text);
  font-size: 13px;
}
label {
  display: grid;
  gap: 6px;
  min-width: 0;
}
textarea,
input {
  border: 1px solid var(--el-border-color);
  color: var(--ink);
  background: var(--paper);
  width: 100%;
  min-width: 0;
  min-height: 36px;
  border-radius: 7px;
  padding: 8px;
  line-height: 1.5;
}
textarea {
  resize: vertical;
  font-family: monospace;
}
.hint {
  color: var(--muted);
  line-height: 1.7;
  background: var(--soft);
  padding: 10px;
  border-radius: 8px;
}
.scroll {
  max-height: 36vh;
}
.scroll th {
  position: sticky;
  top: 0;
}
.scroll :is(td, th) {
  height: 32px;
  padding-inline: 8px;
}
</style>
