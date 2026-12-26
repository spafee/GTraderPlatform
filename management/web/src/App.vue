<script setup lang="ts">
import { onMounted, onUnmounted } from 'vue'
import { useSession } from './session'
import LoginPage from './LoginPage.vue'
import Workbench from './Workbench.vue'
const session = useSession()
let validation: number
onMounted(() => {
  validation = window.setInterval(session.revalidate, 30000)
  document.addEventListener('visibilitychange', session.revalidate)
  window.addEventListener('manager:expired', session.expired)
  session.restore()
})
onUnmounted(() => {
  window.clearInterval(validation)
  document.removeEventListener('visibilitychange', session.revalidate)
  window.removeEventListener('manager:expired', session.expired)
})
</script>
<template>
  <p v-if="session.checking" role="status" class="loading">正在连接管理服务…</p>
  <LoginPage v-else-if="!session.user" />
  <Workbench v-else :user="session.user" />
</template>
