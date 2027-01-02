<script setup lang="ts">
import { shallowRef } from 'vue'
import { api, ApiError, errorText } from '../api'
import {
  categories,
  grants,
  roleSummary,
  scopeSummary,
  parameterSummary,
  type Edit,
  type AccessSnapshot,
} from './model'
import { useAccessDraft } from './useAccessDraft'
import AccountPicker from '../shared/AccountPicker.vue'
import AccountScope from './AccountScope.vue'
const props = defineProps<{ edit: Edit; snapshot: AccessSnapshot; runtime?: boolean }>()
const emit = defineEmits<{ close: [blocked: boolean]; saved: [name: string, created: boolean] }>()
const {
  endpoint,
  assigning,
  department,
  departments,
  action,
  reset,
  lock,
  accountLogin,
  accountId,
  title,
  confirmLabel,
  toggle,
  revoke,
  create,
  enabled,
  name,
  password,
  confirmPassword,
  roleName,
  groupName,
  permissions,
  all,
  accountGroups,
  limitMarkets,
  selectedMarkets,
  accounts,
  reason,
  affected,
  affectedSessions,
  summary,
  selectedGroup,
  selectedRole,
  validate,
  body,
} = useAccessDraft(props.edit, props.snapshot)
const visible = shallowRef(true)
const review = shallowRef(false)
const busy = shallowRef(false)
const blocked = shallowRef(false)
const error = shallowRef('')

function preview() {
  error.value = validate()
  review.value = !error.value
}

async function save() {
  if (!review.value || busy.value || blocked.value) return
  busy.value = true
  error.value = ''
  try {
    const result = await api<{ ok: boolean }>('/api/access/' + (revoke ? 'revoke' : endpoint), {
      method: revoke || create || reset || lock ? 'POST' : 'PUT',
      body: JSON.stringify(body()),
    })
    if (!result.ok) throw new Error('操作结果未知，请先核对记录')
    emit('saved', name.value, create)
  } catch (e) {
    error.value = errorText(e)
    blocked.value = !(e instanceof ApiError && e.status === 400)
    if (!blocked.value) review.value = false
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <el-dialog
    v-model="visible"
    append-to-body
    :title="review ? '核对变更' : title"
    width="min(570px,94vw)"
    :close-on-click-modal="false"
    :close-on-press-escape="!busy"
    :show-close="!busy"
    @closed="emit('close', blocked)"
  >
    <form v-if="!review" class="editor" @submit.prevent="preview">
      <div v-if="create" class="field">
        <label for="access-name">{{
          edit.kind === 'users' ? '登录名' : categories[edit.kind] + '名称'
        }}</label>
        <el-input
          id="access-name"
          v-model="name"
          :maxlength="edit.kind === 'users' ? 32 : 40"
          :placeholder="
            edit.kind === 'users' ? '3–32 位，小写字母开头，可带数字和下划线' : '创建后不可更名'
          "
          autocomplete="off"
        />
      </div>
      <p v-else class="summary">{{ name }}</p>
      <template v-if="edit.kind === 'users'">
        <div v-if="assigning" class="field">
          <label for="access-department">所属部门</label>
          <input
            id="access-department"
            v-model="department"
            list="access-departments"
            class="department"
            placeholder="选择或输入部门，清空可解除归属"
            autocomplete="off"
          />
          <datalist id="access-departments">
            <option v-for="d in departments" :key="d" :value="d" />
          </datalist>
          <p class="note">部门只用于人员归类。用户组、权限和在线会话保持不变。</p>
        </div>
        <div v-else-if="accountLogin" class="field">
          <span>绑定交易账户</span>
          <AccountPicker v-model="accountId" :runtime="runtime" label="选择交易账户" />
          <p class="note">
            <template v-if="runtime">绑定运行批次 {{ snapshot.currentRun || '不可用' }}。</template>
            仅查询该账户的资料、交易和资金。此登录名只用于平台，不修改柜台密码。
          </p>
        </div>
        <div v-else-if="!toggle && !reset && !lock" class="field">
          <label for="access-group">所属用户组</label>
          <el-select id="access-group" v-model="groupName" filterable placeholder="选择用户组">
            <el-option v-for="g in snapshot.groups" :key="g.name" :value="g.name" :label="g.name" />
          </el-select>
          <div v-if="selectedGroup" class="note">
            {{ selectedGroup.role }} · {{ scopeSummary(selectedGroup) }} · 市场参数
            {{ parameterSummary(selectedGroup) }}<br />{{ roleSummary(selectedRole?.permissions ?? []) }}
          </div>
        </div>
        <template v-if="create || reset">
          <div class="field">
            <label for="access-password">{{ create ? '平台初始密码' : '平台临时密码' }}</label>
            <el-input
              id="access-password"
              type="password"
              autocomplete="new-password"
              v-model="password"
              placeholder="含字母和数字，至少 12 个字符且不超过 72 字节"
            />
          </div>
          <div class="field">
            <label for="access-confirm">确认密码</label>
            <el-input
              id="access-confirm"
              type="password"
              autocomplete="new-password"
              v-model="confirmPassword"
              placeholder="再次输入新密码"
            />
          </div>
          <p class="note">下次登录必须修改密码。请勿填写柜台交易密码。</p>
        </template>
        <p v-if="lock" class="warn">
          {{
            action === 'lock'
              ? '立即结束所有会话，解锁前无法登录。'
              : '解除登录锁定并清除失败次数。已禁用用户仍需另行启用。'
          }}
        </p>
      </template>
      <template v-if="edit.kind === 'roles'">
        <div class="field">
          <span>功能权限 · 已选 {{ permissions.length }} 项</span>
          <div class="grants" role="group" aria-label="功能权限">
            <label v-for="grant in snapshot.permissions" :key="grant" :title="grant">
              <input type="checkbox" v-model="permissions" :value="grant" />{{ grants[grant] ?? grant }}
            </label>
          </div>
          <p class="note">维护、导出等权限需同时勾选对应的查询权限。操作日志仅适用于全部账户范围。</p>
        </div>
      </template>
      <template v-if="edit.kind === 'groups'">
        <div class="field">
          <label for="access-role">绑定角色</label>
          <el-select id="access-role" v-model="roleName" filterable placeholder="选择角色">
            <el-option v-for="r in snapshot.roles" :key="r.name" :value="r.name" :label="r.name" />
          </el-select>
          <p v-if="selectedRole" class="note">{{ roleSummary(selectedRole.permissions) }}</p>
        </div>
        <div class="field">
          <label><input type="checkbox" v-model="limitMarkets" /> 限定市场参数范围</label>
          <el-select
            v-if="limitMarkets"
            v-model="selectedMarkets"
            multiple
            filterable
            id="access-parameter-markets"
            aria-label="参数市场"
            placeholder="选择允许的交易所"
          >
            <el-option
              v-for="code in snapshot.parameterMarkets"
              :key="code"
              :label="code"
              :value="code"
            />
          </el-select>
          <p class="note">
            {{ limitMarkets ? '仅限所选市场' : '全部市场' }} ·
            适用于参数草稿、单笔手数上限和风险度预警线的查询与审批。交易账户范围另行设置。
          </p>
        </div>
        <AccountScope v-model:all="all" v-model:groups="accountGroups" v-model:accounts="accounts" />
      </template>
      <p v-if="revoke || toggle" class="warn">
        {{
          revoke
            ? '关闭该用户在所有设备上的会话，仍可重新登录。'
            : enabled
              ? '启用后，该用户可按所属用户组权限重新登录。'
              : '该用户将立即下线且无法重新登录。'
        }}
      </p>
      <div class="field">
        <label for="access-reason">操作原因</label>
        <el-input
          id="access-reason"
          v-model="reason"
          :maxlength="200"
          placeholder="写入操作日志，请勿填写密码"
        />
      </div>
    </form>
    <template v-else>
      <p class="summary">{{ title }}</p>
      <dl>
        <template v-for="row in summary" :key="row.label">
          <dt>{{ row.label }}</dt>
          <dd>
            <del v-if="row.before">{{ row.before }}</del>{{ row.value }}
          </dd>
        </template>
      </dl>
      <p v-if="assigning" class="note">本次只调整部门，不改变授权或结束会话。</p>
      <p v-else-if="!create" class="warn">
        涉及 {{ affected.size }} 位用户，查询时共
        {{ affectedSessions }} 个在线会话。确认后将结束相关用户的全部会话。
      </p>
      <p v-else class="note">确认后立即生效，操作原因将写入日志。</p>
    </template>
    <p v-if="error" role="alert" class="problem negative">
      {{ error }}{{ blocked ? '。请关闭后核对最新记录。' : '' }}
    </p>
    <template #footer>
      <el-button :disabled="busy" @click="visible = false">{{
        blocked ? '关闭并刷新' : '取消'
      }}</el-button>
      <el-button v-if="review && !blocked" :disabled="busy" @click="review = false">返回修改</el-button>
      <el-button v-if="!review" type="primary" @click="preview">核对变更</el-button>
      <el-button
        v-else-if="!blocked"
        :type="revoke || action === 'lock' || (toggle && !enabled) ? 'danger' : 'primary'"
        :loading="busy"
        @click="save"
        >{{ confirmLabel }}</el-button
      >
    </template>
  </el-dialog>
</template>
<style scoped>
.department {
  width: 100%;
  box-sizing: border-box;
  border: 1px solid var(--el-border-color);
  border-radius: 4px;
  padding: 8px 11px;
  font: inherit;
  color: inherit;
  background: var(--el-input-bg-color, white);
}
.department:focus {
  outline: 1px solid var(--el-color-primary);
}
.editor,
.field {
  display: grid;
  gap: 14px;
  min-width: 0;
  grid-template-columns: minmax(0, 1fr);
}
.field {
  gap: 6px;
}
.summary {
  font-weight: 600;
  color: var(--ink);
  overflow-wrap: anywhere;
}
.grants {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  padding: 8px 10px;
  background: var(--soft);
  border-radius: 8px;
  gap: 2px 8px;
}
.grants label {
  display: flex;
  align-items: center;
  min-height: 32px;
  cursor: pointer;
  gap: 5px;
}
.grants input {
  accent-color: var(--accent);
  margin: 0;
}
.note {
  color: var(--muted);
  font-size: 12px;
  overflow-wrap: anywhere;
  line-height: 1.65;
}
.warn {
  font-size: 13px;
  line-height: 1.65;
}
dl {
  display: grid;
  grid-template-columns: auto minmax(0, 1fr);
  gap: 10px 20px;
  padding: 14px 16px;
  border-radius: 8px;
  background: var(--soft);
}
dt,
del {
  color: var(--muted);
}
del {
  display: block;
}
dd {
  margin: 0;
  word-break: break-word;
  line-height: 1.6;
}
.problem {
  margin-top: 14px;
}
@media (max-width: 520px) {
  .grants {
    grid-template-columns: repeat(2, minmax(0, 1fr));
    font-size: 13px;
  }
}
</style>
