<script setup lang="ts">
import { onMounted, onUnmounted } from 'vue'
import { useSession } from './session'
import LoginPage from './LoginPage.vue'
import Workbench from './Workbench.vue'
const session = useSession()
onMounted(() => {
  window.addEventListener('manager:expired', session.expired)
  session.restore()
})
onUnmounted(() => window.removeEventListener('manager:expired', session.expired))
</script>
<template>
  <p v-if="session.checking" role="status" class="loading">正在连接管理服务…</p>
  <LoginPage v-else-if="!session.user" />
  <Workbench v-else :user="session.user" />
</template>
