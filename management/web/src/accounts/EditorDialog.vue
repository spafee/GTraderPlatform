<script setup lang="ts">
import { computed, reactive, shallowRef, onMounted, onUnmounted } from 'vue'
import ChangeSummary from '../shared/ChangeSummary.vue'
import DecimalField from '../shared/DecimalField.vue'
import { ElMessageBox } from 'element-plus'
import { onBeforeRouteLeave } from 'vue-router'
import { api, ApiError, errorText } from '../api'
import { useSession } from '../session'
import { managedGroups } from '../permissions'
import { groups, statuses, type Account, type AccountFields } from '../types'

const props = defineProps<{ account: Account | null }>()
const emit = defineEmits<{ saved: [result: Account]; close: [] }>()
const rates = {
  marginRate: '保证金率',
  openRate: '开仓手续费',
  closeRate: '平昨手续费',
  todayRate: '平今手续费',
}
const labels = { id: '账户编号', name: '账户名称', group: '账户分组', status: '交易权限', ...rates }
const keys = Object.keys(labels) as (keyof AccountFields)[]
const session = useSession()
const allowedGroups = managedGroups(session.user, groups)
const restricted = props.account && !allowedGroups.includes(props.account.group)
const choices = restricted && props.account ? [props.account.group] : allowedGroups
const defaults: AccountFields = {
  id: '',
  name: '',
  group: groups.find((g) => allowedGroups.includes(g)) ?? groups[0],
  status: '已冻结',
  marginRate: '14',
  openRate: '0.003',
  closeRate: '0.003',
  todayRate: '0.03',
}
function editableFields(account: Account): AccountFields {
  const { id, name, group, status, marginRate, openRate, closeRate, todayRate } = account
  return { id, name, group, status, marginRate, openRate, closeRate, todayRate }
}
const initial = props.account ? editableFields(props.account) : defaults
const draft = reactive({ ...initial })
const reason = shallowRef('')
const busy = shallowRef(false),
  review = shallowRef(false),
  locked = shallowRef(false),
  message = shallowRef('')
const changed = computed(() => keys.filter((k) => draft[k] !== initial[k]))
const dirty = computed(() => !!changed.value.length || !!reason.value)
function reset() {
  Object.assign(draft, initial)
  reason.value = ''
  message.value = ''
}
function check() {
  message.value = ''
  if (!draft.name.trim() || !reason.value.trim()) message.value = '请输入账户名称和操作原因'
  else if (/^0(\.0+)?$/.test(draft.marginRate)) message.value = '保证金率必须大于零'
  else if (props.account && !changed.value.length) message.value = '请先修改配置'
  else review.value = true
}
async function save() {
  if (busy.value || locked.value || !review.value) return
  busy.value = true
  try {
    const value = await api<Account>(
      props.account ? '/api/accounts/' + props.account.id : '/api/accounts',
      {
        method: props.account ? 'PUT' : 'POST',
        body: JSON.stringify({ ...draft, version: props.account?.version, reason: reason.value.trim() }),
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
          autocomplete="off"
          required
          maxlength="40"
          placeholder="输入账户名称…"
      /></label>
      <label
        >账户分组<select v-model="draft.group" name="group" :disabled="!!restricted">
          <option v-for="g in choices" :key="g">{{ g }}</option>
        </select></label
      >
      <label
        >交易权限<select v-model="draft.status" name="status">
          <option v-for="s in statuses" :key="s">{{ s }}</option>
        </select></label
      >
      <div class="wide muted">IF 股指期货 · 按金额百分比填写，最多 6 位小数</div>
      <label v-for="(label, k) in rates" :key="k"
        >{{ label }}（%）<DecimalField v-model="draft[k]" :name="k" required :precision="6" rate
      /></label>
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
            label: labels[k] + (k in rates ? ' (%)' : ''),
            before: account ? initial[k] : undefined,
            after: draft[k],
          }))
        "
      />
      <p class="muted">仅保存至离线管理库，不会修改历史资金或授予真实交易权限。</p>
      <div class="toolbar end">
        <el-button :disabled="busy" @click="locked ? close() : (review = false)">{{
          locked ? '关闭' : '返回修改'
        }}</el-button><el-button type="primary" :loading="busy" :disabled="locked" @click="save"
          >确认保存</el-button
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
</style>
