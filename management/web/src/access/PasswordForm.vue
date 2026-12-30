<script setup lang="ts">
import { shallowRef } from 'vue'
import { api, ApiError, errorText } from '../api'
import { useSession } from '../session'
import { passwordError, passwordPolicy } from './password'

const emit = defineEmits<{ cancel: [] }>()
const session = useSession()
const current = shallowRef('')
const password = shallowRef('')
const confirmation = shallowRef('')
const error = shallowRef('')
const blocked = shallowRef(false)
const busy = defineModel<boolean>('busy', { default: false })

async function save() {
  if (busy.value || blocked.value) return
  error.value = !current.value ? '请填写当前密码' : passwordError(password.value, confirmation.value)
  if (!error.value && current.value === password.value) error.value = '新密码不能与当前密码相同'
  if (error.value) return
  busy.value = true
  try {
    const result = await api<{ ok: boolean }>('/api/password', {
      method: 'POST',
      body: JSON.stringify({ currentPassword: current.value, newPassword: password.value }),
    })
    if (!result.ok) throw new Error('改密结果未知，请重新登录核实')
    session.passwordChanged()
  } catch (e) {
    error.value = errorText(e)
    blocked.value = !(e instanceof ApiError && e.status === 400)
  } finally {
    current.value = password.value = confirmation.value = ''
    busy.value = false
  }
}

async function cancel() {
  if (!session.user?.mustChangePassword && !blocked.value) return emit('cancel')
  busy.value = true
  try {
    await session.logout()
  } catch (e) {
    error.value = errorText(e)
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <form class="password-form" @submit.prevent="save">
    <p>
      平台登录名 · <strong>{{ session.user?.username }}</strong>
    </p>
    <p v-if="session.user?.mustChangePassword">初始或重置密码仅用于改密。请设置新密码后再登录工作台。</p>
    <p class="muted">仅修改平台登录密码，请勿输入柜台交易密码。改密后所有设备需重新登录。</p>
    <input type="hidden" autocomplete="username" :value="session.user?.username" />
    <label
      >当前密码<el-input
        type="password"
        name="currentPassword"
        autocomplete="current-password"
        required
        v-model="current"
        :disabled="busy || blocked"
    /></label>
    <label
      >新密码<el-input
        type="password"
        name="newPassword"
        autocomplete="new-password"
        required
        v-model="password"
        :disabled="busy || blocked"
    /></label>
    <small class="muted">{{ passwordPolicy }}</small>
    <label
      >确认新密码<el-input
        type="password"
        name="confirmation"
        autocomplete="new-password"
        required
        v-model="confirmation"
        :disabled="busy || blocked"
    /></label>
    <span v-if="error" role="alert" class="negative">{{ error }}</span>
    <div class="actions">
      <el-button :disabled="busy" @click="cancel">{{
        session.user?.mustChangePassword || blocked ? '退出登录' : '取消'
      }}</el-button>
      <el-button v-if="!blocked" type="primary" native-type="submit" :loading="busy">确认修改</el-button>
    </div>
  </form>
</template>
<style scoped>
.password-form,
label {
  display: grid;
  gap: 14px;
  line-height: 1.55;
  overflow-wrap: anywhere;
}
label {
  gap: 5px;
}
.actions {
  display: flex;
  justify-content: flex-end;
}
</style>
