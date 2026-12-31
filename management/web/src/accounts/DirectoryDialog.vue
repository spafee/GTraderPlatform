<script setup lang="ts">
import { shallowRef } from 'vue'
import { api, ApiError, errorText } from '../api'
import { accountTypes, openingStatuses, statusLabel } from '../types'
import ChangeSummary from '../shared/ChangeSummary.vue'
import AccountPicker from './AccountPicker.vue'
import DraftFields from './DraftFields.vue'
import { draftNote, groupKinds, type Directory, type DirectoryAction } from './directory'
import { useDirectoryChange } from './useDirectoryChange'

const props = defineProps<{ action: DirectoryAction; directory: Directory; allowedGroups: string[] }>()
const emit = defineEmits<{ saved: [notice: string, firstID?: string]; close: [blocked: boolean] }>()
const {
  title,
  account,
  group,
  template,
  batch,
  selectedTemplate,
  traders,
  funds,
  counters,
  source,
  sourceID,
  reason,
  preview,
} = useDirectoryChange(props.action, props.directory)
const review = shallowRef<ReturnType<typeof preview>>()
const busy = shallowRef(false)
const blocked = shallowRef(false)
const message = shallowRef('')
const visible = shallowRef(true)

function check() {
  message.value = ''
  try {
    review.value = preview()
  } catch (e) {
    message.value = errorText(e)
  }
}
async function save() {
  const change = review.value
  if (!change || busy.value || blocked.value) return
  busy.value = true
  try {
    const result = await api<{ count?: number }>(change.path, {
      method: change.method,
      body: JSON.stringify(change.payload),
    })
    emit(
      'saved',
      change.items ? '已开户 ' + result.count + ' 户' : title + '已完成',
      change.items?.[0].id,
    )
  } catch (e) {
    message.value = errorText(e)
    blocked.value = !(e instanceof ApiError && e.status === 400)
    if (!blocked.value) review.value = undefined
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <el-dialog
    v-model="visible"
    append-to-body
    :title="(review ? '核对 · ' : '') + title"
    width="min(560px,94vw)"
    :close-on-click-modal="false"
    :show-close="!busy"
    :close-on-press-escape="!busy"
    @closed="emit('close', blocked)"
  >
    <form v-if="!review" id="directory-edit" class="form" @submit.prevent="check">
      <p v-if="account" class="full">
        <strong>{{ account.name }}</strong> · {{ account.id }} · {{ account.group }}
      </p>
      <template v-if="action.kind === 'group'">
        <label
          >账户组名称<input
            name="groupName"
            required
            maxlength="40"
            v-model="group.name"
            :disabled="!!action.group"
        /></label>
        <label
          >组织类型<select name="groupKind" v-model="group.kind">
            <option v-for="kind in groupKinds" :key="kind">{{ kind }}</option>
          </select></label
        >
        <label class="full"
          >上级组<select name="parentGroup" v-model="group.parent">
            <option value="">无上级组</option>
            <option
              v-for="g in directory.groups"
              :key="g.name"
              :value="g.name"
              :disabled="g.name === group.name"
            >
              {{ g.name }}
            </option>
          </select></label
        >
        <p class="full muted">组织层级仅用于归类。授权给上级组不会自动授予下级组权限。</p>
      </template>
      <template v-else-if="action.kind === 'template'">
        <label
          >模板名称<input
            name="templateName"
            v-model="template.name"
            maxlength="40"
            required
            :disabled="!!action.template"
        /></label>
        <label
          >初始状态<select name="status" v-model="template.status">
            <option v-for="s in openingStatuses" :key="s" :value="s">{{ statusLabel(s) }}</option>
          </select></label
        >
        <label
          >主子关系<select name="level" required v-model="template.level">
            <option v-if="template.level === '独立账户'" disabled value="独立账户">待归类</option>
            <option v-for="level in ['主账户', '子账户']" :key="level">{{ level }}</option>
          </select></label
        >

        <label class="full"
          >账户类型<select name="accountType" v-model="template.type">
            <option v-for="type in accountTypes" :key="type">{{ type }}</option>
          </select></label
        >
        <DraftFields :draft="template" @change="(key, value) => (template[key] = value)" />
      </template>
      <template v-else-if="action.kind === 'batch'">
        <label
          >开户模板<select name="template" v-model="batch.template" @change="batch.parent = ''" required>
            <option value="">请选择</option>
            <option
              v-for="t in directory.templates.filter((t) => t.level !== '独立账户')"
              :key="t.name"
              :value="t.name"
            >
              {{ t.name }} · v{{ t.version }}
            </option>
          </select></label
        >
        <label
          >账户组<select name="group" v-model="batch.group" required @change="batch.parent = ''">
            <option value="">请选择</option>
            <option v-for="name in allowedGroups" :key="name">{{ name }}</option>
          </select></label
        >
        <p v-if="selectedTemplate" class="full muted">
          {{ selectedTemplate.level }} · {{ selectedTemplate.type }} ·
          {{ statusLabel(selectedTemplate.status) }}
        </p>
        <div class="full field" v-if="selectedTemplate?.level === '子账户' && batch.group">
          <label for="batch-parent">上级主账户</label>
          <AccountPicker
            v-model="batch.parent"
            id="batch-parent"
            :key="batch.group"
            level="主账户"
            :group="batch.group"
          />
        </div>
        <label class="full"
          >账户清单（每行一户，最多 100 户）<textarea
            name="batchRows"
            rows="5"
            v-model="batch.text"
            placeholder="账户编号与名称用空格或制表符隔开，可从两列表格粘贴"
            required
          />
        </label>
        <p class="full muted">本批使用同一模板和账户组。任一行失败将取消整批开户。</p>
      </template>
      <template v-else-if="action.kind === 'bindings'">
        <label class="full"
          >交易员业务编号<textarea
            v-model="traders"
            rows="2"
            placeholder="多个编号用空格或换行分隔，与管理用户名无关"
            name="traders"
          />
        </label>
        <div v-if="action.profile.bindings.funds.length" class="full field">
          <label for="funds-accounts">旧资金关联</label>
          <AccountPicker
            v-model="funds"
            multiple
            purpose="资金账户"
            id="funds-accounts"
            :group="action.profile.account.group"
            :exclude="action.profile.account.id"
          />
        </div>
        <label v-if="action.profile.bindings.counters.length" class="full"
          >旧柜台映射<textarea
            v-model="counters"
            rows="3"
            placeholder="每行一个映射，如 SIM 100086，保留大小写"
            name="counters"
          />
        </label>
        <p class="full muted">每类最多 50 条。清空后保存将解除对应绑定。</p>
      </template>
      <template v-else-if="action.kind === 'copy'">
        <div class="full field">
          <label for="copy-account">来源账户</label>
          <AccountPicker
            id="copy-account"
            v-model="sourceID"
            :exclude="action.account.id"
            @selected="source = $event"
          />
        </div>
        <p class="full muted">只复制四项旧费率草稿，不复制资金、绑定、状态及权限。</p>
      </template>
      <p v-else class="full warn">
        终端 {{ action.terminal.name }} · {{ action.terminal.id }}。仅变更本地模拟登录。
      </p>
      <label class="full"
        >操作原因<input
          name="reason"
          v-model="reason"
          required
          maxlength="200"
          placeholder="写入操作日志"
      /></label>
    </form>
    <template v-else>
      <ChangeSummary :rows="review.rows" :reason="reason" />
      <div v-if="review.items" class="batch">
        <strong>共 {{ review.items.length }} 户</strong>
        <p v-for="item in review.items" :key="item.id">{{ item.id }} · {{ item.name }}</p>
      </div>
      <p v-if="['copy', 'template', 'batch'].includes(action.kind)" class="muted">{{ draftNote }}</p>
      <p v-if="action.kind === 'template' || action.kind === 'batch'" class="muted">
        账户继承开户时的模板版本。修改模板不影响已有账户。
      </p>
    </template>
    <p v-if="message" class="negative" role="alert">
      {{ message }}{{ blocked ? '。请关闭后核对最新状态。' : '' }}
    </p>
    <template #footer>
      <el-button :disabled="busy" @click="visible = false">{{
        blocked ? '关闭并刷新' : '取消'
      }}</el-button>
      <el-button v-if="!review" type="primary" native-type="submit" form="directory-edit"
        >核对变更</el-button
      >
      <template v-else-if="!blocked">
        <el-button :disabled="busy" @click="review = undefined">返回修改</el-button>
        <el-button
          :type="action.kind === 'terminal' && action.action !== 'enable' ? 'danger' : 'primary'"
          :loading="busy"
          @click="save"
          >{{ action.kind === 'batch' ? '确认开户' : '确认保存' }}</el-button
        >
      </template>
    </template>
  </el-dialog>
</template>
<style scoped>
.form {
  display: grid;
  gap: 14px;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  overflow-wrap: anywhere;
}
label,
.field {
  display: grid;
  gap: 6px;
  min-width: 0;
}
.full {
  grid-column: 1/-1;
}
input,
textarea,
select {
  font: inherit;
  color: inherit;
  min-width: 0;
  width: 100%;
  border: 1px solid #cbd5e5;
  border-radius: 6px;
  background: white;
  padding: 8px;
}
textarea {
  resize: vertical;
}
p {
  line-height: 1.6;
  font-size: 13px;
  overflow-wrap: anywhere;
}
.negative {
  margin-top: 12px;
}
.batch {
  max-height: 180px;
  overflow: auto;
  background: var(--soft);
  border-radius: 7px;
  padding: 12px;
  margin: 10px 0;
}
@media (max-width: 520px) {
  .form {
    grid-template-columns: minmax(0, 1fr);
  }
}
</style>
