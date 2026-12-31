<script setup lang="ts">
import { computed, reactive, shallowRef, onMounted, onUnmounted } from 'vue'
import ChangeSummary from '../shared/ChangeSummary.vue'
import DraftFields from './DraftFields.vue'
import AccountPicker from './AccountPicker.vue'
import { defaultDraft, displayAccountField, rates, statusChoices } from './directory'
import { ElMessageBox } from 'element-plus'
import { onBeforeRouteLeave } from 'vue-router'
import { api, ApiError, errorText } from '../api'
import {
  accountTypes,
  accountPurposes,
  levels,
  statusLabel,
  type Account,
  type AccountFields,
} from '../types'

const props = defineProps<{ account: Account | null; allowedGroups: string[] }>()
const emit = defineEmits<{ saved: [result: Account]; close: [] }>()
const labels = {
  id: '账户编号',
  name: '账户名称',
  group: '账户分组',
  status: '账户状态',
  level: '主子关系',
  purpose: '账户用途',
  type: '账户类型',
  parent: '上级主账户',
  ...rates,
}
const keys = Object.keys(labels) as (keyof AccountFields)[]
const restricted =
  props.account && (props.account.parentHidden || !props.allowedGroups.includes(props.account.group))
const choices = restricted && props.account ? [props.account.group] : props.allowedGroups
const statuses = statusChoices(props.account)
const defaults: AccountFields = {
  id: '',
  name: '',
  group: choices[0] ?? '',
  level: '独立账户',
  purpose: '交易账户',
  type: '模拟',
  parent: '',
  status: '已冻结',
  ...defaultDraft,
}
function editableFields(account: Account): AccountFields {
  const {
    id,
    name,
    group,
    status,
    level,
    purpose,
    type,
    parent,
    marginRate,
    openRate,
    closeRate,
    todayRate,
  } = account
  return {
    id,
    name,
    group,
    status,
    level,
    purpose,
    type,
    parent,
    marginRate,
    openRate,
    closeRate,
    todayRate,
  }
}
const initial = props.account ? editableFields(props.account) : defaults
const draft = reactive({ ...initial })
const reason = shallowRef('')
const confirmID = shallowRef('')
const closing = computed(() => draft.status === '已销户')
const paused = computed(() => props.account?.status === '已停用')
const busy = shallowRef(false),
  review = shallowRef(false),
  locked = shallowRef(false),
  message = shallowRef('')
const changed = computed(() => keys.filter((k) => draft[k] !== initial[k]))
const dirty = computed(() => !!changed.value.length || !!reason.value)
function reset() {
  Object.assign(draft, initial)
  reason.value = ''
  confirmID.value = ''
  message.value = ''
}
function check() {
  message.value = ''
  confirmID.value = ''
  draft.name = draft.name.trim()
  if (!draft.group) message.value = '请选择账户分组'
  else if (draft.level === '子账户' && !draft.parent && !props.account?.parentHidden)
    message.value = '请选择同组主账户'
  else if (!draft.name.trim() || !reason.value.trim()) message.value = '请输入账户名称和操作原因'
  else if (/^0(\.0+)?$/.test(draft.marginRate)) message.value = '保证金率必须大于零'
  else if (props.account && !changed.value.length) message.value = '请先修改配置'
  else review.value = true
}
async function save() {
  if (busy.value || locked.value || !review.value || (closing.value && confirmID.value !== draft.id))
    return
  busy.value = true
  try {
    const value = await api<Account>(
      props.account ? '/api/accounts/' + props.account.id : '/api/accounts',
      {
        method: props.account ? 'PUT' : 'POST',
        body: JSON.stringify({
          ...draft,
          ...(props.account?.parentHidden
            ? { level: undefined, purpose: undefined, type: undefined, parent: undefined }
            : {}),
          version: props.account?.version,
          reason: reason.value.trim(),
        }),
      },
    )
    emit('saved', value)
  } catch (err) {
    message.value = errorText(err)
    locked.value = !(err instanceof ApiError) || [0, 409].includes(err.status) || err.status >= 500
    if (locked.value) message.value += '。请关闭窗口，刷新并核对账户或操作日志。'
  } finally {
    busy.value = false
  }
}
async function discard() {
  if (busy.value) return false
  if (locked.value || !dirty.value) return true
  return ElMessageBox.confirm('未保存的内容将被丢弃。', '放弃当前修改？', {
    confirmButtonText: '放弃修改',
    cancelButtonText: '继续编辑',
  }).then(
    () => true,
    () => false,
  )
}
async function close() {
  if (await discard()) emit('close')
}
function warn(e: BeforeUnloadEvent) {
  if (dirty.value) e.preventDefault()
}
onMounted(() => window.addEventListener('beforeunload', warn))
onUnmounted(() => window.removeEventListener('beforeunload', warn))
onBeforeRouteLeave(discard)
</script>
<template>
  <el-dialog
    :model-value="true"
    :title="review ? '复核账户配置' : account ? '编辑账户配置' : '新增账户'"
    width="min(540px, 94vw)"
    :before-close="close"
    :close-on-click-modal="false"
    append-to-body
  >
    <form v-if="!review" class="editor" @submit.prevent="check">
      <label
        >账户编号<input
          v-model="draft.id"
          name="id"
          required
          :disabled="!!account"
          pattern="[0-9]{6,18}"
          inputmode="numeric"
          title="6 至 18 位数字"
          maxlength="18"
          placeholder="6 至 18 位数字…"
          autocomplete="off"
      /></label>
      <label
        >账户名称<input
          v-model="draft.name"
          name="name"
          :disabled="paused"
          autocomplete="off"
          required
          maxlength="40"
          placeholder="输入账户名称…"
      /></label>
      <label
        >账户分组<select
          v-model="draft.group"
          name="group"
          :disabled="!!restricted || paused"
          @change="draft.parent = ''"
        >
          <option v-for="g in choices" :key="g">{{ g }}</option>
        </select></label
      >
      <label
        >账户状态<select v-model="draft.status" name="status">
          <option v-for="s in statuses" :value="s" :key="s">{{ statusLabel(s) }}</option>
        </select></label
      >
      <label
        >主子关系<select
          v-model="draft.level"
          name="level"
          :disabled="paused || account?.parentHidden"
          @change="draft.parent = ''"
        >
          <option v-for="level in levels" :value="level" :key="level">{{ level }}</option>
        </select></label
      >
      <label
        >账户用途<select
          v-model="draft.purpose"
          name="purpose"
          :disabled="paused || account?.parentHidden"
        >
          <option v-for="purpose in accountPurposes" :key="purpose">{{ purpose }}</option>
        </select></label
      >
      <label :class="{ wide: draft.level !== '子账户' }"
        >账户类型<select
          v-model="draft.type"
          name="accountType"
          :disabled="paused || account?.parentHidden"
        >
          <option v-for="type in accountTypes" :value="type" :key="type">{{ type }}</option>
        </select></label
      >
      <div v-if="draft.level === '子账户'" class="parent-picker">
        <label for="parent-account">上级主账户</label>
        <span v-if="account?.parentHidden" class="muted">无权查看上级，保留原有关系</span>
        <span v-else-if="paused">{{ draft.parent }}</span>
        <AccountPicker
          v-else
          :key="draft.group"
          id="parent-account"
          v-model="draft.parent"
          level="主账户"
          :group="draft.group"
          :exclude="draft.id"
        />
      </div>
      <p v-if="paused" class="wide warn">
        已停用账户仅可恢复至已冻结或销户。销户前须清零资金、解除关系并结束全部登录。
      </p>
      <DraftFields v-else :draft="draft" @change="(key, value) => (draft[key] = value)" />
      <label class="wide"
        >操作原因<input
          v-model="reason"
          name="reason"
          required
          maxlength="200"
          autocomplete="off"
          placeholder="说明本次操作原因，写入日志…"
      /></label>
      <div class="wide toolbar">
        <button class="link" type="button" @click="reset">还原草稿</button>
        <div class="grow"></div>
        <el-button @click="close">取消</el-button
        ><el-button type="primary" native-type="submit">复核配置</el-button>
      </div>
    </form>
    <div v-else>
      <h3>{{ draft.name }} · {{ draft.id }}</h3>
      <ChangeSummary
        :reason="reason"
        :rows="
          (account ? changed : keys).map((k) => ({
            label: labels[k],
            before: account ? displayAccountField(k, initial[k]) : undefined,
            after: displayAccountField(k, draft[k]),
          }))
        "
      />
      <p class="muted">仅保存至离线管理库。IF 旧费率草稿不参与试算，账户状态不下发交易系统。</p>
      <p
        v-if="
          account &&
          draft.status !== account.status &&
          ['已冻结', '已停用', '已销户'].includes(draft.status)
        "
        class="warn"
      >
        确认后将结束该账户的全部模拟登录。
      </p>
      <label v-if="closing" class="close-check"
        >销户不可撤销，请重新输入账户编号<input
          v-model="confirmID"
          name="confirmID"
          inputmode="numeric"
          autocomplete="off"
          maxlength="18"
      /></label>
      <div class="toolbar end">
        <el-button :disabled="busy" @click="locked ? close() : (review = false)">{{
          locked ? '关闭' : '返回修改'
        }}</el-button><el-button
          type="primary"
          :loading="busy"
          :disabled="locked || (closing && confirmID !== draft.id)"
          @click="save"
          >{{ closing ? '确认销户' : '确认保存' }}</el-button
        >
      </div>
    </div>
    <p role="alert" v-if="message" class="negative">{{ message }}</p>
  </el-dialog>
</template>
<style scoped>
.editor {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 16px;
}
.wide {
  grid-column: 1/-1;
}
.editor label {
  display: grid;
  gap: 6px;
}
input,
select {
  border: 1px solid #cbd5e5;
  background: white;
  padding: 8px;
  border-radius: 6px;
  width: 100%;
  min-width: 0;
}
input:disabled {
  background: var(--soft);
}
p,
h3 {
  overflow-wrap: anywhere;
}
p {
  margin-top: 14px;
}
h3 {
  margin-bottom: 10px;
}
.end {
  margin-top: 20px;
}
.parent-picker,
.close-check {
  display: grid;
  gap: 6px;
  min-width: 0;
}
.close-check {
  color: var(--down);
  margin-top: 12px;
}
@media (max-width: 520px) {
  .editor {
    grid-template-columns: minmax(0, 1fr);
  }
}
</style>
