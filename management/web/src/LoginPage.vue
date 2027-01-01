<script setup lang="ts">
import { shallowRef } from 'vue'
import { LockKeyhole, UserRound } from '@lucide/vue'
import PasswordForm from './access/PasswordForm.vue'
import Brand from './Brand.vue'
import { useSession } from './session'
const session = useSession()
const username = shallowRef('')
const password = shallowRef('')
const code = shallowRef('')
const busy = shallowRef(false)
async function submit() {
  if (busy.value) return
  busy.value = true
  await session.login(username.value.trim(), password.value, code.value.trim())
  busy.value = false
  password.value = code.value = ''
}
</script>
<template>
  <main class="login">
    <section class="panel">
      <Brand />
      <template v-if="session.user?.mustChangePassword">
        <h1>请修改登录密码</h1>
        <PasswordForm />
      </template>
      <template v-else>
        <h1>登录管理工作台</h1>
        <p class="muted">离线模拟环境 · 请使用平台登录名和密码，勿填柜台密码</p>
        <form @submit.prevent="submit">
          <label
            >管理用户名<el-input
              name="username"
              required
              autocomplete="username"
              v-model="username"
              :prefix-icon="UserRound"
              size="large"
              placeholder="请输入用户名…"
          /></label>
          <label
            >密码<el-input
              name="password"
              required
              autocomplete="current-password"
              type="password"
              v-model="password"
              :prefix-icon="LockKeyhole"
              size="large"
              show-password
              placeholder="请输入密码…"
          /></label>
          <label
            >动态口令<el-input
              v-model="code"
              name="code"
              autocomplete="one-time-code"
              inputmode="numeric"
              maxlength="6"
              size="large"
              placeholder="仅已启用的用户填写 6 位口令"
          /></label>
          <span v-if="session.passwordUpdated" role="status" class="positive"
            >密码已修改，请使用新密码重新登录</span
          >
          <span v-else-if="session.message" role="alert" class="negative">{{ session.message }}</span>
          <el-button type="primary" size="large" native-type="submit" :loading="busy">登录</el-button>
        </form>
      </template>
    </section>
  </main>
</template>
<style scoped>
.login {
  min-height: 100dvh;
  display: grid;
  place-items: center;
  padding: 20px;
  background: radial-gradient(ellipse at 70% 15%, #e5edff, transparent 65%), var(--bg);
}
.login section {
  width: min(100%, 400px);
  padding: clamp(22px, 4vw, 38px);
  box-shadow: 0 16px 55px #254b9410;
}
.login .brand {
  padding: 0;
  height: auto;
  margin-bottom: 36px;
}
h1 + .password-form {
  margin-top: 16px;
}
p {
  margin: 7px 0 26px;
}
form {
  display: grid;
  gap: 18px;
}
label {
  display: grid;
  gap: 7px;
  font-weight: 520;
}
</style>
