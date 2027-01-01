<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { api, errorText } from '../api'
import { useRead } from '../useRead'
import { useSession } from '../session'

const emit = defineEmits<{ cancel: [] }>()
const busy = defineModel<boolean>('busy', { default: false })
const session = useSession()
const { data, error } = useRead<{ available: boolean; enabled: boolean }>(computed(() => '/api/mfa'))
const enrollment = shallowRef<{ secret: string; ticket: string }>()
const password = shallowRef('')
const code = shallowRef('')
const failure = shallowRef('')
const action = computed(() => (data.value?.enabled ? 'disable' : enrollment.value ? 'confirm' : 'begin'))
const labels = { begin: '获取绑定密钥', confirm: '确认启用', disable: '确认停用' }
const ready = computed(
  () =>
    data.value?.available &&
    (action.value === 'confirm' || !!password.value) &&
    (action.value === 'begin' || /^[0-9]{6}$/.test(code.value)),
)
async function submit() {
  if (busy.value || !ready.value) return
  busy.value = true
  failure.value = ''
  const op = action.value
  const body = JSON.stringify({
    action: op,
    password: password.value || undefined,
    ticket: enrollment.value?.ticket,
    code: code.value || undefined,
  })
  try {
    if (op === 'begin') {
      enrollment.value = await api('/api/mfa', { method: 'POST', body })
    } else {
      const result = await api<{ ok: boolean }>('/api/mfa', { method: 'POST', body })
      if (!result.ok) throw new Error('请重新登录核对动态口令状态')
      enrollment.value = undefined
      session.factorChanged(op === 'confirm')
    }
  } catch (e) {
    failure.value = errorText(e)
  } finally {
    password.value = code.value = ''
    busy.value = false
  }
}
</script>
<template>
  <form @submit.prevent="submit">
    <p>{{ session.user?.username }} · {{ data ? (data.enabled ? '已启用' : '未启用') : '正在查询' }}</p>
    <p v-if="error" role="alert">{{ error }}</p>
    <p v-else-if="data && !data.available">本实例未配置动态口令密钥，请联系管理员。</p>
    <template v-else-if="data">
      <p class="muted">启用或停用后，所有设备均需重新登录。</p>
      <template v-if="enrollment">
        <p>请在验证器中手动添加基于时间的账户，使用以下密钥。请勿转发或截图。</p>
        <code>{{ enrollment.secret }}</code>
        <p class="muted">
          SHA-1 · 6 位 · 30 秒。请在 5 分钟内输入动态口令确认，关闭窗口将不显示此密钥。
        </p>
      </template>
      <template v-else>
        <p v-if="data.enabled">停用后，仅需密码即可登录。请填写尚未使用的动态口令。</p>
        <p v-else>登录时，除管理密码外还需验证器生成的 6 位口令。请先妥善保管验证器备份。</p>
        <label
          >当前密码<el-input
            required
            type="password"
            name="factorPassword"
            v-model="password"
            autocomplete="current-password"
        /></label>
      </template>
      <label v-if="action !== 'begin'"
        >动态口令<el-input
          required
          name="factorCode"
          inputmode="numeric"
          maxlength="6"
          autocomplete="one-time-code"
          v-model="code"
      /></label>
    </template>
    <p v-if="failure" role="alert" class="negative">{{ failure }}</p>
    <footer>
      <el-button :disabled="busy" @click="emit('cancel')">返回</el-button>
      <el-button
        v-if="data?.available"
        native-type="submit"
        :type="data.enabled ? 'danger' : 'primary'"
        :loading="busy"
        :disabled="!ready"
        >{{ labels[action] }}</el-button
      >
    </footer>
  </form>
</template>
<style scoped>
form,
label {
  display: grid;
  gap: 10px;
}
p {
  margin: 0;
  line-height: 1.6;
}
code {
  display: block;
  overflow-wrap: anywhere;
  user-select: all;
  padding: 12px;
  background: var(--bg);
}
footer {
  text-align: right;
  margin-top: 8px;
}
</style>
