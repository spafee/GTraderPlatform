<script setup lang="ts">
import BusinessRows from '../BusinessRows.vue'
import { computed, nextTick, onBeforeUnmount, ref, shallowRef, watch } from 'vue'
import { useRoute } from 'vue-router'
import { ElMessage } from 'element-plus'
import { Calculator, LockKeyhole, RefreshCw } from '@lucide/vue'
import { api, errorText } from '../api'
import { useRead } from '../useRead'
import { useSession } from '../session'
import TrialRange from './TrialRange.vue'
import TrialDialog from './TrialDialog.vue'
import TrialHistory from './TrialHistory.vue'
import {
  initial,
  kinds,
  rangeName,
  states,
  validate,
  validSnapshot,
  type Batch,
  type Detail,
  type Dialog,
  type Input,
  type Options,
  type Preview,
} from './trial'

const session = useSession()
const route = useRoute()
const options = useRead<Options>(shallowRef('/api/settlements/options'))
const input = ref<Input>()
const origin = shallowRef<Detail>()
const pending = shallowRef(false)
const error = shallowRef('')
const inspecting = shallowRef<Dialog>()
const revision = shallowRef(0)
const top = ref<HTMLElement>()
const contracts = computed(() => [
  ...new Set(origin.value?.statement.positions.map((position) => position.contract)),
])
let request: AbortController | undefined
function invalidate() {
  request?.abort()
  request = undefined
  pending.value = false
  error.value = ''
}
function reset() {
  invalidate()
  origin.value = undefined
  input.value = options.data.value
    ? initial(
        session.user?.businessDay ? { day: session.user.businessDay, ...route.query } : route.query,
        options.data.value,
      )
    : undefined
}
watch(
  [options.data, () => route.query],
  () => {
    inspecting.value = undefined
    reset()
  },
  { immediate: true },
)
watch(
  [options.data, () => route.query.id],
  async ([catalog, id], _, cleanup) => {
    if (!catalog || typeof id !== 'string' || !/^\d+$/.test(id)) return
    const controller = new AbortController()
    cleanup(() => controller.abort())
    try {
      const detail = await api<Detail>('/api/settlements/' + id, { signal: controller.signal })
      if (!controller.signal.aborted && detail.batch.id === id) view(detail.batch)
    } catch (e) {
      if (!controller.signal.aborted) error.value = errorText(e)
    }
  },
  { immediate: true },
)
watch(input, invalidate, { deep: true, flush: 'sync' })
onBeforeUnmount(invalidate)
function revise(detail: Detail, kind: 'correction' | 'recalc') {
  if (!session.can('settlement.write') || detail.batch.state !== 'approved') return
  inspecting.value = undefined
  const { day, scope, target, id } = detail.batch
  origin.value = detail
  input.value = {
    day,
    scope,
    target,
    kind,
    baseId: id,
    contract: kind === 'correction' ? (contracts.value[0] ?? '') : '',
    price: '',
  }
  void nextTick(() => top.value?.scrollIntoView?.({ block: 'start' }))
}
async function preview() {
  if (!input.value || pending.value || !options.data.value) return
  const query = { ...input.value }
  error.value = validate(query, options.data.value, origin.value)
  if (error.value) return
  const controller = new AbortController()
  request = controller
  pending.value = true
  try {
    const preview = await api<Preview>('/api/settlements/preview', {
      method: 'POST',
      body: JSON.stringify(query),
      signal: controller.signal,
    })
    if (controller.signal.aborted) return
    if (!preview.token || !validSnapshot(preview.statement, query))
      throw new Error('试算范围、来源或版本不符，请核对后再查询')
    inspecting.value = { mode: 'preview', input: query, preview, origin: origin.value }
  } catch (e) {
    if (!controller.signal.aborted) error.value = errorText(e)
  } finally {
    if (!controller.signal.aborted) {
      pending.value = false
      request = undefined
    }
  }
}
function close(refresh: boolean) {
  inspecting.value = undefined
  if (refresh) revision.value++
}
function saved(batch: Batch) {
  close(true)
  if (origin.value) reset()
  ElMessage.success('试算 #' + batch.id + ' · ' + states[batch.state] + '，正式结算保持冻结')
}
function view(batch: Batch, compareId?: string) {
  invalidate()
  inspecting.value = { mode: 'saved', batch, compareId }
}
</script>
<template>
  <div class="stack">
    <section class="panel" ref="top">
      <div class="phead">
        <h2>{{ origin ? '修订试算' : '试算范围' }}</h2>
        <span class="grow" />
        <RouterLink class="link" to="/settlement">结算前检查</RouterLink>
        <button type="button" class="icon" aria-label="刷新试算范围" @click="options.refresh">
          <RefreshCw :size="16" />
        </button>
      </div>
      <form v-if="options.data.value && input" @submit.prevent="preview">
        <div class="bar">
          <template v-if="origin">
            <strong>原批次 #{{ origin.batch.id }} · {{ input.day }} · {{ rangeName(input) }}</strong>
            <span>{{ kinds[input.kind] }}</span>
            <template v-if="input.kind === 'correction'">
              <select v-model="input.contract" aria-label="更正合约" class="entry" required>
                <option v-for="contract in contracts" :key="contract" :value="contract">
                  {{ contract }}
                </option>
              </select>
              <input
                class="entry price"
                aria-label="假设结算价"
                v-model.trim="input.price"
                inputmode="decimal"
                placeholder="填写假设结算价"
                maxlength="19"
                autocomplete="off"
                required
              />
            </template>
            <button type="button" class="link" @click="reset">取消修订</button>
          </template>
          <TrialRange
            v-else
            :options="options.data.value"
            v-model:day="input.day"
            v-model:scope="input.scope"
            v-model:target="input.target"
          />
          <span class="grow" />
          <el-button type="primary" native-type="submit" :icon="Calculator" :loading="pending"
            >预览试算</el-button
          >
        </div>
        <p v-if="origin" class="muted foot">
          {{
            input.kind === 'correction'
              ? '仅更正本次试算假设价，最多 8 位小数，须符合最小变动价位及涨跌幅限制。'
              : '重算读取当前已生效资料，原试算假设价不自动沿用。'
          }}修订需独立复核，保留原批次。
        </p>
        <p v-if="error" class="negative foot" role="alert">{{ error }}</p>
      </form>
      <p v-else-if="options.error.value" class="negative inset" role="alert">
        {{ options.error.value }}
      </p>
      <p class="inset muted" role="status" v-else>正在查询可见范围…</p>
      <div class="hold">
        <LockKeyhole :size="16" />
        <div>
          管理端试算 · 正式结算保持冻结
          <p>缺少平台共享截止与权威核账凭据。批准试算只归档快照，不入账、不切换交易日。</p>
        </div>
      </div>
    </section>
    <TrialHistory :options="options.data.value" :revision="revision" @view="view" />
    <TrialDialog
      v-if="inspecting"
      :context="inspecting"
      @close="close"
      @saved="saved"
      @revise="revise"
    />

    <BusinessRows page="trial" :day="input?.day" />
  </div>
</template>
<style scoped>
@import './trial.css';
.panel {
  scroll-margin-top: 72px;
}
.phead {
  gap: 12px;
}
form {
  padding: 0 var(--pad) 12px;
  font-size: 13px;
}
.hold {
  margin: 0 var(--pad) 14px;
  font-size: 13px;
}
.foot {
  margin-top: 10px;
}
.price {
  width: 165px;
}
@media (max-width: 600px) {
  .phead {
    gap: 8px;
  }
  .price {
    width: 150px;
  }
}
</style>
