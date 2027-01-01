<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { ElMessage } from 'element-plus'
import { api, ApiError, errorText } from '../api'
import { useRead } from '../useRead'
import { blank, policyIssue, policySummary, splitCodes, type Template, type Entry } from './model'
import ChangeSummary from '../shared/ChangeSummary.vue'
import PolicyForm from './PolicyForm.vue'
import AccountPicker from '../shared/AccountPicker.vue'

const props = defineProps<{
  account: string
  day: string
  editTemplate: boolean
  source: Entry | null
}>()
const emit = defineEmits<{ close: [refresh: boolean] }>()
const accounts = ref(props.account)
const lookup = ref('')
watch(lookup, (id) => {
  if (id) {
    accounts.value = splitCodes(accounts.value + ',' + id).join(', ')
    lookup.value = ''
  }
})
const selected = ref('')
const name = ref('')
const policy = ref(blank())
const reason = ref('')
const from = ref(props.day)
const until = ref('')
const preview = ref(false)
const error = ref('')
const pending = ref(false)
const uncertain = ref(false)
const ids = computed(() => splitCodes(accounts.value))
const templates = useRead<{ items: Template[] }>(computed(() => '/api/mandates/templates'))
const template = computed(() => templates.data.value?.items.find((t) => t.name === selected.value))
watch(template, (t) => {
  name.value = t?.name || ''
  policy.value = t ? { ...structuredClone(t.policy), manual: t.policy.manual ?? true } : blank()
})
const rows = computed(() => [
  ...(props.editTemplate
    ? [{ label: '模板名称', after: name.value.trim() + ' · v' + ((template.value?.version || 0) + 1) }]
    : [
        { label: '交易账户（' + ids.value.length + '）', after: ids.value.join('、') },
        { label: '生效区间', after: from.value + ' 至 ' + (until.value || '长期') },
        {
          label: '权限来源',
          after: template.value ? selected.value + ' · v' + template.value.version : '独立设置',
        },
      ]),
  ...policySummary(policy.value),
])
function back() {
  preview.value = false
  error.value = ''
}
function preflight() {
  error.value = ''
  if (props.editTemplate && !name.value.trim()) error.value = '请填写模板名称'
  else if (
    !props.editTemplate &&
    (!ids.value.length || ids.value.length > 100 || ids.value.some((a) => !/^\d{6,18}$/.test(a)))
  )
    error.value = '请输入 1 至 100 个有效账户编号'
  else if (!props.editTemplate && (!from.value || (until.value && until.value < from.value)))
    error.value = '请核对生效区间'
  else if (!reason.value.trim()) error.value = '请填写操作原因'
  else error.value = policyIssue(policy.value)
  preview.value = !error.value
}
function inherit() {
  const p = props.source?.policy
  if (p)
    policy.value = {
      orderLots: p.orderLots,
      grossLots: p.grossLots,
      dayLots: p.dayLots,
      childScope: p.childScope,
      manual: p.manual ?? true,
      restrictCounters: p.restrictCounters ?? false,
      counters: [...(p.counters ?? [])],
      markets: [...p.markets],
      products: [...p.products],
      contracts: [...p.contracts],
      rights: [...p.rights],
    }
}
async function save() {
  if (pending.value || !preview.value || uncertain.value) return
  pending.value = true
  error.value = ''
  try {
    const change = props.editTemplate
      ? { name: name.value.trim(), version: template.value?.version || 0, policy: policy.value }
      : {
          accounts: ids.value,
          from: from.value,
          until: until.value,
          template: selected.value,
          templateVersion: template.value?.version || 0,
          ...(template.value ? {} : { policy: policy.value }),
        }
    await api('/api/mandates' + (props.editTemplate ? '/templates' : ''), {
      method: 'POST',
      body: JSON.stringify({ ...change, reason: reason.value.trim() }),
    })
    ElMessage.success(
      props.editTemplate ? '模板已保存，原申请保留原版本' : ids.value.length + ' 户已提交，等待独立复核',
    )
    emit('close', true)
  } catch (e) {
    error.value = errorText(e)
    uncertain.value = !(e instanceof ApiError) || !e.status || e.status >= 500 || e.status === 409
  } finally {
    pending.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    :title="editTemplate ? '权限模板' : '申请交易权限'"
    width="min(760px,94vw)"
    :close-on-click-modal="false"
    :show-close="!pending"
    :close-on-press-escape="!pending"
    @close="emit('close', uncertain)"
  >
    <template v-if="!preview">
      <div v-if="!editTemplate" class="targets">
        <label
          >授权账户 <small>每批最多 100 户，逐户复核</small
          ><el-input
            type="textarea"
            v-model="accounts"
            aria-label="授权账户编号"
            :rows="2"
            placeholder="输入多个编号，以逗号或换行分隔"
        /></label>
        <AccountPicker v-model="lookup" label="检索并添加账户" />
        <div class="date-pair">
          <label>生效交易日<input v-model="from" aria-label="生效交易日" type="date" required /></label
          ><label
            >截止交易日 <small>留空长期有效</small
            ><input v-model="until" aria-label="截止交易日" type="date" :min="from"
          /></label>
        </div>
      </div>
      <div class="template">
        <label
          >{{ editTemplate ? '模板版本' : '权限来源'
          }}<select v-model="selected" aria-label="选择权限模板">
            <option value="">{{ editTemplate ? '新增模板' : '独立设置' }}</option>
            <option v-for="t in templates.data.value?.items" :key="t.name" :value="t.name">
              {{ t.name }} · v{{ t.version }}
            </option>
          </select></label
        >
        <label v-if="editTemplate"
          >模板名称<el-input v-model="name" aria-label="模板名称" maxlength="40" :disabled="!!template"
        /></label>
        <el-button v-else-if="source && !template" @click="inherit">带入当前权限</el-button>
      </div>
      <p v-if="templates.error.value" class="negative">{{ templates.error.value }}</p>
      <PolicyForm v-if="editTemplate || !template" v-model="policy" />
      <ChangeSummary v-else :rows="policySummary(template.policy)" reason="按当前模板版本申请" />
      <el-input
        v-model="reason"
        placeholder="填写操作原因（必填）"
        aria-label="操作原因"
        maxlength="200"
      />
    </template>
    <template v-else
      ><ChangeSummary :rows="rows" :reason="reason" />
      <p class="notice">
        {{
          editTemplate
            ? '修改模板不会追溯修改以前的申请。'
            : '批准后以生效日替换旧授权。到期后不会恢复旧权限。账户限制仍然优先。'
        }}
      </p>
    </template>
    <p role="alert" v-if="error" class="negative">{{ error }}</p>
    <template #footer>
      <div class="toolbar end">
        <el-button :disabled="pending" @click="emit('close', uncertain)">{{
          uncertain ? '关闭并刷新' : '取消'
        }}</el-button>
        <el-button v-if="preview && !uncertain" :disabled="pending" @click="back">返回编辑</el-button>
        <el-button v-if="!preview" type="primary" @click="preflight">核对变更</el-button>
        <el-button v-else-if="!uncertain" type="primary" :loading="pending" @click="save">{{
          editTemplate ? '确认保存' : '提交申请'
        }}</el-button>
      </div>
    </template>
  </el-dialog>
</template>
<style scoped>
.targets {
  display: grid;
  gap: 10px;
}
label {
  display: block;
  min-width: 0;
  color: var(--text);
  font-size: 13px;
}
small {
  color: var(--muted);
  font-size: 12px;
}
label .el-input,
label .el-textarea,
label select,
input {
  margin-top: 5px;
}
.date-pair,
.template {
  display: flex;
  align-items: end;
  gap: 12px;
  flex-wrap: wrap;
}
.date-pair label,
.template label {
  flex: 1 1 190px;
}
.template {
  margin: 12px 0;
}
select,
input {
  display: block;
  width: 100%;
  min-width: 0;
  background: white;
  height: 34px;
  padding: 4px 8px;
  border: 1px solid var(--line);
  border-radius: 6px;
  font: inherit;
  color: var(--ink);
}
p {
  margin: 10px 0;
}
.notice {
  background: var(--soft);
  border-radius: 8px;
  padding: 10px;
  font-size: 13px;
}
</style>
