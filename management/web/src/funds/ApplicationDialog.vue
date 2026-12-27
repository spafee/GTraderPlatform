<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { api, ApiError, errorText } from '../api'
import AccountPicker from '../accounts/AccountPicker.vue'
import DecimalField from '../shared/DecimalField.vue'
import CurrencyPicker from './CurrencyPicker.vue'
import RequestFacts from './RequestFacts.vue'
import {
  actions,
  amount,
  kinds,
  newClientID,
  signed,
  transfer,
  validateApplication,
  type Application,
  type Balances,
  type Currency,
  type FundRequest,
  type Kind,
  type Preview,
} from './model'

const props = defineProps<{
  account: string
  currency: string
  info?: Balances
  original?: FundRequest
}>()
const emit = defineEmits<{ close: [refresh: boolean]; saved: [request: FundRequest] }>()
const clientId = newClientID()
const kind = shallowRef<Kind | ''>(props.original ? 'reversal' : '')
const currency = shallowRef(props.currency || 'CNY')
const rule = shallowRef<Currency>()
const targetRule = shallowRef<Currency>()
const value = shallowRef('')
const peer = shallowRef('')
const peerCurrency = shallowRef('')
const reason = shallowRef('')
const pending = shallowRef(false)
const blocked = shallowRef(false)
const message = shallowRef('')
const confirmed = shallowRef<{ input: Application; preview: Preview }>()
const balance = computed(() => props.info?.items.find((row) => row.currency === currency.value))

function changeKind() {
  value.value = ''
  peer.value = ''
  peerCurrency.value = ''
  targetRule.value = undefined
  message.value = ''
}
async function preview() {
  if (pending.value || confirmed.value || blocked.value) return
  if (!kind.value) {
    message.value = '请选择业务类型'
    return
  }
  const input: Application = { kind: kind.value, clientId, reason: reason.value.trim() }
  if (props.original) input.originalId = props.original.id
  else {
    input.account = props.account
    input.currency = currency.value
    input.amount = value.value.trim()
    if (transfer(kind.value)) input.peer = peer.value
    if (kind.value === 'convert') input.peerCurrency = peerCurrency.value
  }
  message.value = validateApplication(input, rule.value, props.info)
  if (message.value) return
  if (kind.value === 'convert' && targetRule.value?.code !== peerCurrency.value) {
    message.value = '目标币种精度规则不可用'
    return
  }
  pending.value = true
  try {
    const preview = await api<Preview>('/api/funds/preview', {
      method: 'POST',
      body: JSON.stringify(input),
    })
    if (!preview.token || !preview.request) throw new Error('预览信息不完整，未提交申请')
    confirmed.value = { input, preview }
  } catch (e) {
    message.value = e instanceof ApiError && e.status === 0 ? '预览失败，尚未提交申请' : errorText(e)
  } finally {
    pending.value = false
  }
}
async function save() {
  if (pending.value || blocked.value || !confirmed.value) return
  const { input, preview } = confirmed.value
  pending.value = true
  try {
    const row = await api<FundRequest>('/api/funds/requests', {
      method: 'POST',
      body: JSON.stringify({ ...input, token: preview.token }),
    })
    if (!row.id || row.clientId !== clientId) throw new Error('未收到匹配的申请回执')
    emit('saved', row)
  } catch (e) {
    message.value = errorText(e)
    blocked.value = !(e instanceof ApiError && e.status === 400)
    if (!blocked.value) confirmed.value = undefined
  } finally {
    pending.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    append-to-body
    :title="confirmed ? '核对资金申请' : original ? '申请冲正' : '发起资金申请'"
    width="min(520px,94vw)"
    :show-close="!pending"
    :close-on-click-modal="false"
    :close-on-press-escape="!pending"
    @close="emit('close', blocked)"
  >
    <template v-if="confirmed">
      <RequestFacts :item="confirmed.preview.request" :hold="confirmed.preview.hold" preview />
      <p class="note">借方资金在申请时冻结，批准后扣减，驳回后释放。需由其他有权限的操作员复核。</p>
    </template>
    <form v-else id="fund-application" @submit.prevent="preview">
      <fieldset :disabled="pending">
        <template v-if="original">
          <strong>原申请 #{{ original.id }} · {{ kinds[original.kind] }}</strong>
          <p>{{ original.account }} · {{ amount(original.amount) }} {{ original.currency }}</p>
          <p v-if="original.peer">
            {{ original.peer }} · {{ amount(original.peerAmount) }} {{ original.peerCurrency }}
          </p>
          <p class="warn">按原过账金额反向记账，原申请和流水保留。</p>
        </template>
        <template v-else>
          <strong>{{ account }} · {{ info?.day }}</strong>
          <label
            >业务类型
            <select name="kind" v-model="kind" @change="changeKind" required>
              <option value="">请选择</option>
              <option
                v-for="(label, id) in actions"
                :key="id"
                :value="id"
                :disabled="
                  (id === 'deposit' && !info?.deposit) || (id === 'withdraw' && !info?.withdraw)
                "
              >
                {{ label }}
              </option>
            </select>
          </label>
          <div class="field">
            <label for="fund-currency">{{ kind === 'convert' ? '卖出币种' : '业务币种' }}</label>
            <CurrencyPicker id="fund-currency" v-model="currency" @rule="rule = $event" />
            <small v-if="balance" class="muted"
              >可办理扣款 {{ amount(balance.spendable) }} {{ currency }}</small
            >
          </div>
          <div v-if="transfer(kind)" class="field">
            <label for="fund-peer">收款账户</label>
            <AccountPicker id="fund-peer" v-model="peer" :exclude="account" />
            <small v-if="kind === 'allocation'" class="muted">仅支持直接关联的主子账户互相划拨。</small>
          </div>
          <div v-if="kind === 'convert'" class="field">
            <label for="fund-target-currency">买入币种</label>
            <CurrencyPicker
              id="fund-target-currency"
              v-model="peerCurrency"
              @rule="targetRule = $event"
            />
            <small class="muted">仅按当日卖出币种至买入币种的结算汇率换算。</small>
          </div>
          <div class="field">
            <label for="fund-amount"
              >{{ kind === 'convert' ? '卖出金额' : '申请金额'
              }}{{ rule ? '（' + rule.code + '）' : '' }}</label
            >
            <DecimalField
              id="fund-amount"
              name="amount"
              v-model="value"
              :signed="signed(kind)"
              :precision="rule?.digits ?? 8"
              :disabled="!kind || !rule"
              maxlength="25"
              required
              :placeholder="signed(kind) ? '正数增加，负数扣减' : '请输入正数'"
            />
            <small class="muted" v-if="rule"
              >{{ rule.digits ? '最多 ' + rule.digits + ' 位小数' : '仅允许整数'
              }}{{ signed(kind) ? '，正数增加，负数扣减' : '' }}</small
            >
          </div>
        </template>
        <label
          >申请原因<input
            name="reason"
            v-model="reason"
            maxlength="200"
            autocomplete="off"
            required
            placeholder="写入操作日志"
        /></label>
      </fieldset>
    </form>
    <p v-if="message" role="alert" class="negative">{{ message }}</p>
    <p v-if="blocked" class="warn">请先核对申请记录，勿重复申请。申请标识 {{ clientId }}</p>
    <template #footer>
      <el-button :disabled="pending" @click="emit('close', blocked)">{{
        blocked ? '关闭并刷新' : '取消'
      }}</el-button>
      <el-button
        v-if="!confirmed"
        native-type="submit"
        form="fund-application"
        type="primary"
        :loading="pending"
        >预览申请</el-button
      >
      <template v-else-if="!blocked">
        <el-button :disabled="pending" @click="confirmed = undefined">返回修改</el-button>
        <el-button type="primary" :loading="pending" @click="save">提交申请</el-button>
      </template>
    </template>
  </el-dialog>
</template>
<style scoped>
fieldset,
.field,
label {
  display: grid;
  gap: 6px;
  grid-template-columns: minmax(0, 1fr);
  min-width: 0;
}
fieldset {
  border: 0;
  padding: 0;
  gap: 12px;
  margin: 0;
}
input,
select {
  border: 1px solid #cbd5e5;
  border-radius: 6px;
  color: var(--ink);
  background: var(--paper);
  padding: 8px;
  width: 100%;
  min-width: 0;
}
p {
  overflow-wrap: anywhere;
  line-height: 1.6;
}
.note {
  color: var(--muted);
  font-size: 13px;
}
.negative {
  margin-top: 12px;
}
</style>
