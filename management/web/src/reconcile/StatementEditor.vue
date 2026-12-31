<script setup lang="ts">
import { computed, ref, shallowRef } from 'vue'
import { ElMessage } from 'element-plus'
import { api, errorText } from '../api'
import { fields, statement, type Book, type StatementRow, type Snapshot } from './model'
import StatementDiff from './StatementDiff.vue'

const props = defineProps<{ book: Book }>()
const emit = defineEmits<{ close: [id?: string] }>()
const source = shallowRef<'manual' | 'csv'>('manual')
const rows = ref<StatementRow[]>(props.book.items.map((r) => ({ currency: r.currency, values: {} })))
const reason = shallowRef(''),
  csv = shallowRef(''),
  ack = shallowRef(false)
const error = shallowRef(''),
  busy = shallowRef(false),
  blocked = shallowRef(false)
const preview = shallowRef<{ snapshot: Snapshot; token: string }>()
const payload = computed(() => ({
  account: props.book.account,
  reason: reason.value.trim(),
  source: props.book.split ? 'split' : source.value,
  csv: props.book.split ? '' : source.value === 'csv' ? csv.value : statement(props.book, rows.value),
}))
const ready = computed(
  () =>
    !blocked.value &&
    !!reason.value.trim() &&
    ack.value &&
    (source.value === 'csv' ? !!csv.value : rows.value.length > 0),
)
function template() {
  const content = statement(
    props.book,
    props.book.items.map((r) => ({ currency: r.currency, values: {} })),
  )
  const link = document.createElement('a')
  link.href = URL.createObjectURL(new Blob(['\uFEFF', content], { type: 'text/csv;charset=utf-8' }))
  link.download = 'statement-' + props.book.account + '-' + props.book.day + '.csv'
  link.click()
  setTimeout(() => URL.revokeObjectURL(link.href), 1000)
}
async function readFile(event: Event) {
  const file = (event.target as HTMLInputElement).files?.[0]
  csv.value = ''
  error.value = ''
  if (!file) return
  if (!file.size || file.size > 180 * 1024 || !file.name.toLowerCase().endsWith('.csv')) {
    error.value = '请选择非空的 UTF-8 CSV 文件，大小不超过 180 KiB'
    return
  }
  busy.value = true
  try {
    csv.value = new TextDecoder('utf-8', { fatal: true }).decode(await file.arrayBuffer())
  } catch {
    error.value = '读取失败，请确认文件为 UTF-8 CSV'
  } finally {
    busy.value = false
  }
}
async function submit() {
  if (!ready.value || busy.value) return
  const confirming = !!preview.value
  busy.value = true
  error.value = ''
  try {
    const init = {
      method: 'POST',
      body: JSON.stringify({ ...payload.value, token: preview.value?.token }),
    }
    if (!confirming) {
      preview.value = await api('/api/reconcile/preview', init)
    } else {
      const { id } = await api<{ id: string }>('/api/reconcile', init)
      ElMessage.success('对账快照 #' + id + ' 已保存')
      emit('close', id)
    }
  } catch (e) {
    error.value = errorText(e)
    blocked.value = confirming
  } finally {
    busy.value = false
  }
}
function reset() {
  preview.value = undefined
  error.value = ''
}
</script>
<template>
  <el-dialog
    :model-value="true"
    :title="preview ? '确认对账结果' : '录入模拟柜台对账单'"
    width="min(900px,94vw)"
    :close-on-click-modal="false"
    :close-on-press-escape="!busy"
    :show-close="!busy"
    @close="emit('close')"
  >
    <div class="recon">
      <template v-if="preview">
        <StatementDiff :snapshot="preview.snapshot" />
        <p class="sub">对账说明　{{ reason }}</p>
        <p class="muted">保存后保留当前内外账面和汇率快照。存在差异时需处理并交由其他人复核。</p>
      </template>
      <template v-else>
        <div class="block">
          <strong>{{ book.account }} · {{ book.name }}</strong
          >　柜台 {{ book.counter }} / {{ book.external }}
          <p>交易日 {{ book.day }}　截止 {{ book.cutoff }}</p>
        </div>
        <p v-if="book.split">已汇总柜台分账单 {{ book.statements?.join('、') }}，请核对各币种差异。</p>
        <template v-else
          ><div class="bar sub">
            <el-button
              :type="source === 'manual' ? 'primary' : 'default'"
              :disabled="busy"
              @click="source = 'manual'"
              >手工录入</el-button
            >
            <el-button
              :type="source === 'csv' ? 'primary' : 'default'"
              :disabled="busy"
              @click="source = 'csv'"
              >导入 CSV</el-button
            >
            <span class="grow" /><button class="link" @click="template">下载空白模板</button>
          </div>
          <template v-if="source === 'manual'">
            <p class="muted sub">
              只填写外部资料给出的金额。缺科目请留空，缺整行请移除该币种。每行横向滚动可查看所有科目。
            </p>
            <div class="scroll">
              <table aria-label="柜台金额录入">
                <thead>
                  <tr>
                    <th>币种</th>
                    <th v-for="label in fields" :key="label">{{ label }}</th>
                    <th>操作</th>
                  </tr>
                </thead>
                <tbody>
                  <tr v-for="(row, i) in rows" :key="i">
                    <td>
                      <input
                        v-model="row.currency"
                        :aria-label="'第' + (i + 1) + '行币种'"
                        class="money-input currency"
                        maxlength="3"
                        :disabled="busy"
                        @change="row.currency = row.currency.toUpperCase()"
                      />
                    </td>
                    <td v-for="(label, k) in fields" :key="k">
                      <input
                        v-model="row.values[k]"
                        :disabled="busy"
                        :aria-label="row.currency + label"
                        inputmode="decimal"
                        maxlength="26"
                        placeholder="未提供"
                        class="money-input"
                      />
                    </td>
                    <td>
                      <button :disabled="busy" class="link" @click="rows.splice(i, 1)">移除</button>
                    </td>
                  </tr>
                </tbody>
              </table>
            </div>
            <button
              class="link"
              :disabled="rows.length >= 100 || busy"
              @click="rows.push({ currency: '', values: {} })"
            >
              添加币种
            </button>
          </template>
          <template v-else>
            <input
              type="file"
              aria-label="导入对账单文件"
              accept=".csv"
              :disabled="busy"
              @change="readFile"
            />
            <p class="muted sub">
              按模板列名填写 UTF-8 CSV，最多 100 个币种。交易日、截止时间、柜台及外部账号须完全一致。
            </p>
          </template> </template
        ><el-input
          v-model="reason"
          class="sub"
          aria-label="对账说明"
          maxlength="200"
          placeholder="对账说明（必填）"
          :disabled="busy"
        />
        <label
          ><input v-model="ack" type="checkbox" :disabled="busy" />
          已核实柜台资料的归属、交易日与精确截止时刻一致</label
        >
      </template>
      <p v-if="error" role="alert" class="negative sub">{{ error }}</p>
      <div class="bar action">
        <el-button :disabled="busy" @click="emit('close')">{{
          blocked ? '关闭并刷新' : '取消'
        }}</el-button>
        <el-button v-if="preview && !blocked" :disabled="busy" @click="reset">返回修改</el-button>
        <el-button v-if="!blocked" type="primary" :disabled="!ready" :loading="busy" @click="submit">{{
          preview ? '保存快照' : '预览核对'
        }}</el-button>
      </div>
    </div></el-dialog
  >
</template>
<style scoped>
.currency {
  width: 68px !important;
  text-align: left !important;
}
.recon td {
  padding: 4px;
}
.recon :is(td, th):first-child {
  position: sticky;
  left: 0;
  background: var(--paper);
  border-right: 1px solid var(--line);
}
input[type='file'] {
  max-width: 100%;
}
</style>
