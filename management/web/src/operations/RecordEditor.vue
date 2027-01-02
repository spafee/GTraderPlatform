<script setup lang="ts">
import { computed, reactive, shallowRef, watch } from 'vue'
import { useRead } from '../useRead'
import { api, ApiError, errorText } from '../api'
import {
  catalogs,
  lookupFor,
  showField,
  type Kind,
  type Page,
  type RecordRow,
  type Field,
  type Fields,
} from './schema'
import ChangeSummary from '../shared/ChangeSummary.vue'
import RecordLookup from './RecordLookup.vue'
import { validateRecord } from './validation'

const props = defineProps<{ kind: Kind; record: RecordRow; parameterMarkets?: string[] }>()
const emit = defineEmits<{ close: [blocked: boolean]; saved: [row: RecordRow] }>()
const catalog = catalogs[props.kind]
const editing = props.record.version > 0
const visible = shallowRef(true)
const fields: Fields = reactive({ ...props.record.fields })
const templatePath = computed(() =>
  props.kind === 'contract' && !editing && fields.product
    ? '/api/ops/productspec?product=' + encodeURIComponent(fields.product)
    : '',
)
const { data: specPage, error: specError } = useRead<Page>(templatePath)
const spec = computed(() => specPage.value?.items.find((row) => row.fields.product === fields.product))
const applied = shallowRef('')
function applySpec() {
  const row = spec.value
  if (!row) return
  fields.multiplier = row.fields.multiplier
  fields.tick = row.fields.tick
  applied.value = fields.product
}
watch(
  () => fields.product,
  () => {
    if (applied.value && applied.value !== fields.product) {
      fields.multiplier = fields.tick = ''
      applied.value = ''
    }
  },
)
const reason = shallowRef('')
const review = shallowRef(false)
const submitting = shallowRef(false)
const blocked = shallowRef(false)
const message = shallowRef('')
const changed = computed(() => catalog.fields.some((f) => props.record.fields[f.id] !== fields[f.id]))
const wide = !['parameter', 'fx'].includes(props.kind) && catalog.fields.length > 4

// Older clients provided only the original six sets of fields.
function checkedFields() {
  if (props.kind === 'fx' && editing && !Object.hasOwn(fields, 'basis'))
    return { ...fields, basis: 'legacy' }
  return fields
}

function unit(f: Field) {
  if (f.id === 'value')
    return fields.setting === 'maxLots' ? ' 手' : fields.setting === 'riskAlert' ? '%' : ''
  return ''
}
function hint(f: Field) {
  if (f.hint) return f.hint
  if (f.input === 'code') return '大写字母代码'
  if (f.input === 'integer' || unit(f) === ' 手') return '请输入正整数'
  if (f.input === 'decimal') return '最多 8 位小数'
  if (f.optional) return '选填'
  return ''
}
function changedSelection(id: string) {
  if (id === 'arrangement' && fields.arrangement !== 'window') fields.openat = fields.closeat = ''
  if (id === 'entity') fields.internal = ''
  if (id === 'state' && fields.daytype !== 'special')
    fields.daytype = fields.state === 'open' ? 'workday' : 'holiday'
  if (id === 'daytype' && !fields.state && fields.daytype !== 'special')
    fields.state = fields.daytype === 'workday' ? 'open' : 'closed'
}
function preview() {
  for (const id of Object.keys(fields)) fields[id] = fields[id].trim()
  reason.value = reason.value.trim()
  message.value = validateRecord(props.kind, checkedFields())
  if (!message.value && !reason.value) message.value = '请填写变更原因'
  if (!message.value && !changed.value && !(props.kind === 'price' && props.record.state === 'rejected'))
    message.value = '没有需要保存的变更'
  review.value = !message.value
}
async function submit() {
  if (!review.value || blocked.value || submitting.value) return
  submitting.value = true
  message.value = ''
  try {
    const row = await api<RecordRow>('/api/ops/' + props.kind, {
      method: editing ? 'PUT' : 'POST',
      body: JSON.stringify({ fields, version: props.record.version, reason: reason.value }),
    })
    emit('saved', row)
  } catch (e) {
    message.value = errorText(e)
    blocked.value = !(e instanceof ApiError && e.status === 400)
    if (!blocked.value) review.value = false
  } finally {
    submitting.value = false
  }
}
</script>

<template>
  <el-dialog
    v-model="visible"
    :title="(review ? '核对' : editing ? '编辑' : '新增') + catalog.title"
    :width="wide ? 'min(660px,94vw)' : 'min(480px,94vw)'"
    :close-on-click-modal="false"
    :close-on-press-escape="!submitting"
    :show-close="!submitting"
    append-to-body
    @closed="emit('close', blocked)"
  >
    <form v-if="!review" id="ops-editor" class="ops-editor" :class="{ wide }" @submit.prevent="preview">
      <p
        v-if="kind === 'price' || kind === 'session' || kind === 'productsession' || kind === 'contract'"
        class="muted full"
      >
        {{ catalog.hint }}
      </p>
      <div v-for="f in catalog.fields" :key="f.id" class="editor-field">
        <label :for="editing && f.immutable ? undefined : 'ops-' + f.id"
          >{{ f.label }}{{ unit(f) && '（' + unit(f) + '）' }}</label
        >
        <span v-if="editing && f.immutable" class="fixed">{{ showField(f, fields) }}</span>
        <el-select
          v-else-if="f.choices"
          :id="'ops-' + f.id"
          v-model="fields[f.id]"
          placeholder="请选择"
          @change="changedSelection(f.id)"
        >
          <el-option
            v-for="(title, k) in f.choices"
            :key="k"
            :value="k"
            :label="title"
            :disabled="f.id === 'basis' && k === 'legacy'"
          />
        </el-select>
        <el-select
          v-else-if="kind === 'parameter' && f.id === 'market' && parameterMarkets?.length"
          id="ops-market"
          v-model="fields.market"
          filterable
          placeholder="选择已授权市场"
        >
          <el-option v-for="code in parameterMarkets" :key="code" :label="code" :value="code" />
        </el-select>
        <RecordLookup
          v-else-if="f.lookup || f.id === 'internal'"
          :key="f.id === 'internal' ? fields.entity : f.id"
          v-model="fields[f.id]"
          :id="f.id"
          :source="lookupFor(f, fields)"
        />
        <el-input
          v-else
          :id="'ops-' + f.id"
          v-model="fields[f.id]"
          :maxlength="80"
          :placeholder="hint(f)"
          :inputmode="
            f.input === 'integer' || unit(f) === ' 手'
              ? 'numeric'
              : f.input === 'decimal'
                ? 'decimal'
                : 'text'
          "
          :disabled="f.input === 'datetime-local' && fields.arrangement !== 'window'"
          :type="
            f.input === 'datetime-local' || f.input === 'date' || f.input === 'time' ? f.input : 'text'
          "
        />
      </div>
      <div class="editor-field full">
        <div v-if="templatePath" class="muted" aria-live="polite">
          <template v-if="spec">
            {{ fields.product }} 规格 #{{ spec.version }} · 乘数 {{ spec.fields.multiplier }} ·
            最小变动价位 {{ spec.fields.tick }} · {{ spec.fields.tradeunit }}
            <button type="button" class="link" @click="applySpec">套用品种规格</button>
          </template>
          <template v-else>{{
            specError || (specPage ? '该品种尚无规格，请核实后手动填写。' : '正在查询品种规格…')
          }}</template>
        </div>
        <label for="ops-reason">变更原因</label>
        <el-input
          id="ops-reason"
          v-model="reason"
          :maxlength="200"
          type="text"
          placeholder="记录在操作日志中"
        />
      </div>
    </form>
    <template v-else>
      <ChangeSummary
        :reason="reason"
        :rows="
          catalog.fields.map((f) => ({
            label: f.label,
            before: editing ? showField(f, record.fields) : undefined,
            after: showField(f, fields),
          }))
        "
      />
      <p class="muted">仅保存至离线管理库。此次修改不会发布至交易平台。</p>
    </template>
    <p v-if="message" class="problem" role="alert">{{ message }}</p>
    <template #footer>
      <el-button :disabled="submitting" @click="visible = false">{{
        blocked ? '关闭并刷新' : '取消'
      }}</el-button>
      <el-button v-if="review && !blocked" :disabled="submitting" @click="review = false"
        >返回修改</el-button
      >
      <el-button v-if="!review" type="primary" @click="preview">核对变更</el-button>
      <el-button v-else-if="!blocked" type="primary" :loading="submitting" @click="submit">{{
        kind === 'price' ? '提交复核' : '确认保存'
      }}</el-button>
    </template>
  </el-dialog>
</template>

<style scoped>
.ops-editor {
  display: grid;
  grid-template-columns: minmax(0, 1fr);
  gap: 15px;
}
.wide {
  grid-template-columns: repeat(2, minmax(0, 1fr));
}
.full {
  grid-column: 1/-1;
}
p.full {
  font-size: 13px;
}
.editor-field {
  display: grid;
  gap: 6px;
  align-content: start;
  min-width: 0;
  grid-template-columns: minmax(0, 1fr);
}
.editor-field label {
  color: var(--text);
  font-weight: 500;
}
.fixed {
  padding: 7px 10px;
  border-radius: 6px;
  background: var(--soft);
  color: var(--ink);
  overflow-wrap: anywhere;
}
.problem {
  color: #b82a3a;
  margin-top: 12px;
}
@media (max-width: 560px) {
  .wide {
    grid-template-columns: minmax(0, 1fr);
  }
}
</style>
