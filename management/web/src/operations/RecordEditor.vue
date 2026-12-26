<script setup lang="ts">
import { computed, reactive, shallowRef } from 'vue'
import { api, ApiError, errorText } from '../api'
import { catalogs, showField, type Kind, type RecordRow, type Page, type Field } from './schema'
import { useRead } from '../useRead'

const props = defineProps<{ kind: Kind; record: RecordRow }>()
const emit = defineEmits<{ close: []; saved: [row: RecordRow] }>()
const catalog = catalogs[props.kind]
const editing = props.record.version > 0
const visible = shallowRef(true)
const fields = reactive({ ...props.record.fields })
const reason = shallowRef('')
const review = shallowRef(false)
const submitting = shallowRef(false)
const blocked = shallowRef(false)
const message = shallowRef('')
const lookup = catalog.fields.find((f) => f.lookup)?.lookup
const pattern = shallowRef('')
const lookupURL = computed(() =>
  !lookup || editing ? '' : '/api/ops/' + lookup + '?q=' + encodeURIComponent(pattern.value.trim()),
)
const { data: choices, error: lookupError } = useRead<Page>(lookupURL)
const changed = computed(() =>
  catalog.fields.some((f) => props.record.fields[f.id] !== fields[f.id].trim()),
)
function unit(f: Field) {
  if (f.id === 'value')
    return fields.setting === 'maxLots' ? '手' : fields.setting === 'riskAlert' ? '%' : ''
  return ''
}
function hint(f: Field) {
  if (f.hint) return f.hint
  if (f.input === 'code') return '大写字母代码'
  if (f.input === 'integer' || unit(f) === '手') return '请输入正整数'
  if (f.input === 'decimal') return '最多 8 位小数'
  return ''
}

async function submit() {
  if (blocked.value || submitting.value) return
  message.value = ''
  if (!review.value) {
    for (const f of catalog.fields) {
      fields[f.id] = fields[f.id].trim()
      if (f.id !== 'note' && !fields[f.id]) {
        message.value = '请填写' + f.label
        return
      }
    }
    if (!reason.value.trim()) {
      message.value = '请填写变更原因'
      return
    }
    if (!changed.value) {
      message.value = '没有需要保存的变更'
      return
    }
    review.value = true
    return
  }
  submitting.value = true
  try {
    const row = await api<RecordRow>('/api/ops/' + props.kind, {
      method: editing ? 'PUT' : 'POST',
      body: JSON.stringify({ fields, version: props.record.version, reason: reason.value.trim() }),
    })
    emit('saved', row)
  } catch (e) {
    message.value = errorText(e)
    // Only an explicit validation rejection can be corrected and submitted in-place.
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
    width="min(480px, 94vw)"
    :close-on-click-modal="false"
    :close-on-press-escape="!submitting"
    :show-close="!submitting"
    append-to-body
    @closed="emit('close')"
  >
    <form v-if="!review" id="ops-editor" class="ops-editor" @submit.prevent="submit">
      <div v-for="f in catalog.fields" :key="f.id" class="editor-field">
        <label :for="editing && f.immutable ? undefined : 'ops-' + f.id"
          >{{ f.label }}{{ unit(f) && '（' + unit(f) + '）' }}</label
        >
        <span v-if="editing && f.immutable" class="fixed">{{ showField(f, fields) }}</span>
        <el-select v-else-if="f.choices" :id="'ops-' + f.id" v-model="fields[f.id]" placeholder="请选择">
          <el-option v-for="(title, k) in f.choices" :key="k" :value="k" :label="title" />
        </el-select>
        <el-select
          v-else-if="f.lookup"
          :id="'ops-' + f.id"
          v-model="fields[f.id]"
          filterable
          remote
          :remote-method="(q: string) => (pattern = q)"
          placeholder="输入代码或名称检索"
          :loading="!choices && !lookupError"
          :no-data-text="lookupError || '请先维护上级资料'"
        >
          <el-option
            v-for="row in choices?.items"
            :key="row.fields.code"
            :value="row.fields.code"
            :label="row.fields.code + ' · ' + row.fields.name"
          />
        </el-select>
        <el-input
          v-else
          :id="'ops-' + f.id"
          v-model="fields[f.id]"
          :maxlength="80"
          :placeholder="hint(f)"
          :inputmode="f.input === 'integer' ? 'numeric' : f.input === 'decimal' ? 'decimal' : 'text'"
          :type="f.input === 'date' ? 'date' : 'text'"
        />
      </div>
      <div class="editor-field">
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
      <dl class="summary">
        <template v-for="f in catalog.fields" :key="f.id">
          <dt>{{ f.label }}</dt>
          <dd>
            <del v-if="editing && fields[f.id] !== record.fields[f.id]">{{
              showField(f, record.fields)
            }}</del>
            {{ showField(f, fields) }}
          </dd>
        </template>
        <dt>变更原因</dt>
        <dd>{{ reason }}</dd>
      </dl>
      <p class="muted">仅保存至离线管理库。此次修改不会发布至交易平台。</p>
    </template>
    <p v-if="message" class="problem" role="alert">{{ message }}</p>
    <template #footer>
      <el-button :disabled="submitting" @click="visible = false">{{
        blocked ? '关闭' : '取消'
      }}</el-button>
      <el-button v-if="review && !blocked" :disabled="submitting" @click="review = false"
        >返回修改</el-button
      >
      <el-button v-if="!blocked" type="primary" :loading="submitting" @click="submit">{{
        review ? '确认保存' : '核对变更'
      }}</el-button>
    </template>
  </el-dialog>
</template>

<style scoped>
.ops-editor {
  display: grid;
  gap: 15px;
}
.editor-field {
  display: grid;
  gap: 6px;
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
}
.summary {
  display: grid;
  grid-template-columns: auto 1fr;
  gap: 14px;
  font-variant-numeric: tabular-nums;
}
.summary dd {
  text-align: right;
  margin: 0;
  color: var(--ink);
  overflow-wrap: anywhere;
}
.summary del {
  color: var(--muted);
  margin-right: 8px;
}
.problem {
  color: #b82a3a;
  margin-top: 12px;
}
</style>
