<script setup lang="ts">
import { reactive, ref, shallowRef, watch } from 'vue'
import { api, errorText } from '../api'
import { rights, type Entry, type Right, origin } from './model'
const props = defineProps<{ account: string; day: string }>()
defineEmits<{ close: [] }>()
const q = reactive({
  action: 'order',
  contract: 'IF2701',
  at: props.day + 'T02:00',
  direction: 'buy',
  offset: 'open',
  orderType: 'limit',
  purpose: 'speculation',
  mode: 'manual',
  overnight: false,
})
const dimensions: {
  key: 'direction' | 'offset' | 'orderType' | 'purpose' | 'mode'
  label: string
  values: (Right | 'manual')[]
}[] = [
  { key: 'direction', label: '方向', values: ['buy', 'sell'] },
  { key: 'offset', label: '开平', values: ['open', 'close', 'closeToday'] },
  { key: 'orderType', label: '委托类型', values: ['limit', 'market', 'condition'] },
  { key: 'purpose', label: '交易用途', values: ['speculation', 'hedge', 'arbitrage'] },
  { key: 'mode', label: '交易方式', values: ['manual', 'strategy', 'algorithm'] },
]
const result = shallowRef<{ allowed: boolean; reason: string; source: Entry | null }>()
const error = ref('')
const loading = ref(false)
watch(
  () => q.offset,
  () => {
    q.overnight = false
  },
)
watch(q, () => {
  result.value = undefined
  error.value = ''
})
async function check() {
  result.value = undefined
  error.value = ''
  loading.value = true
  try {
    result.value = await api('/api/mandates/check', {
      method: 'POST',
      body: JSON.stringify({
        ...q,
        account: props.account,
        day: props.day,
        contract: q.contract.trim().toUpperCase(),
        at: q.at + ':00Z',
      }),
    })
  } catch (e) {
    error.value = errorText(e)
  } finally {
    loading.value = false
  }
}
</script>
<template>
  <el-dialog :model-value="true" title="权限试算" width="min(560px,94vw)" @close="$emit('close')">
    <p class="muted">账户 {{ account }}　交易日 {{ day }}</p>
    <form @submit.prevent="check">
      <fieldset :disabled="loading">
        <label
          >业务<select v-model="q.action" aria-label="试算业务">
            <option value="order">委托</option>
            <option value="deposit">入金</option>
            <option value="withdraw">出金</option>
          </select></label
        >
        <template v-if="q.action === 'order'">
          <label>合约<input v-model="q.contract" maxlength="24" required /></label>
          <label class="wide"
            >交易时刻（UTC）<input v-model="q.at" type="datetime-local" required
          /></label>
          <label v-for="d in dimensions" :key="d.key"
            >{{ d.label
            }}<select v-model="q[d.key]" :aria-label="d.label">
              <option v-for="v in d.values" :key="v" :value="v">
                {{ v === 'manual' ? '手动' : rights[v] }}
              </option>
            </select></label
          >
          <label v-if="q.offset === 'open'" class="hold"
            ><input v-model="q.overnight" type="checkbox" />隔夜持仓</label
          >
        </template>
      </fieldset>
      <div v-if="result" class="result" role="status">
        <strong :class="result.allowed ? 'positive' : 'negative'">{{
          result.allowed ? '权限检查通过' : '受限 · ' + result.reason
        }}</strong>
        <p v-if="result.source">依据 {{ origin(result.source) }} · 申请 #{{ result.source.id }}</p>
      </div>
      <p role="alert" v-if="error" class="negative">{{ error }}</p>
      <p class="muted">仅核验离线权限、账户状态及适用时段。不会发出委托、变更资金或代替平台风控。</p>
      <div class="toolbar end">
        <el-button @click="$emit('close')">关闭</el-button
        ><el-button type="primary" native-type="submit" :loading="loading">开始试算</el-button>
      </div>
    </form>
  </el-dialog>
</template>
<style scoped>
fieldset {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 12px;
  border: 0;
  margin: 12px 0;
  padding: 0;
  min-width: 0;
}
.wide {
  grid-column: 1/-1;
}
label {
  font-size: 13px;
  color: var(--text);
}
select,
input:not([type='checkbox']) {
  display: block;
  width: 100%;
  min-width: 0;
  background: white;
  height: 34px;
  border: 1px solid var(--line);
  border-radius: 6px;
  font: inherit;
  color: var(--ink);
  margin-top: 5px;
  padding: 4px 8px;
}
.hold {
  display: flex;
  align-items: center;
  gap: 6px;
  margin-top: 18px;
}
p {
  margin: 8px 0 12px;
}
.result {
  background: var(--soft);
  padding: 12px;
  border-radius: 6px;
}
.result p {
  margin-bottom: 0;
  font-size: 12px;
}
</style>
