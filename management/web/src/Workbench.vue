<script setup lang="ts">
import { computed, shallowRef, watch, onMounted, onUnmounted } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import { Search, LogOut, ChevronRight, Menu, X } from '@lucide/vue'
import { ElMessage } from 'element-plus'
import type { User } from './types'
import { useSession } from './session'
import { errorText } from './api'
import { pages } from './navigation'
import Brand from './Brand.vue'
defineProps<{ user: User }>()
const route = useRoute()
const router = useRouter()
const session = useSession()
const nav = shallowRef(false)
const term = shallowRef('')
const search = shallowRef<HTMLInputElement>()
const current = computed(() => pages.find((p) => p.id === route.name))
const allowed = computed(() => current.value?.id !== 'audit' || session.admin)
watch(
  current,
  (p) => {
    nav.value = false
    document.title = (p?.title ?? '管理工作台') + ' · GTrader Manager'
    if (!allowed.value) router.replace('/home')
  },
  { immediate: true },
)
async function exit() {
  try {
    await session.logout()
    await router.replace('/home')
  } catch (e) {
    ElMessage.error(errorText(e))
  }
}
function find() {
  router.push({ name: 'accounts', query: term.value.trim() ? { q: term.value.trim() } : {} })
  term.value = ''
  search.value?.blur()
}
function key(e: KeyboardEvent) {
  if (e.key === 'Escape') nav.value = false
  if (
    (e.metaKey || e.ctrlKey) &&
    e.key.toLowerCase() === 'k' &&
    !document.querySelector('.el-overlay')
  ) {
    e.preventDefault()
    search.value?.focus()
  }
}
onMounted(() => window.addEventListener('keydown', key))
onUnmounted(() => window.removeEventListener('keydown', key))
</script>
<template>
  <a href="#workspace" class="skip" @click.prevent="($refs.workspace as HTMLElement).focus()"
    >跳至工作区</a
  >
  <div class="shell">
    <button v-if="nav" class="veil" aria-label="关闭菜单" @click="nav = false"></button>
    <aside :class="{ expanded: nav }">
      <div class="navtop">
        <Brand /><button class="mobile icon" aria-label="收起菜单" @click="nav = false"><X /></button>
      </div>
      <nav aria-label="主要导航">
        <template v-for="section in ['工作台', '运营管理', '系统']" :key="section">
          <h2>{{ section }}</h2>
          <RouterLink
            v-for="p in pages.filter(
              (item) => item.section === section && (item.id !== 'audit' || session.admin),
            )"
            :key="p.id"
            :to="{ name: p.id }"
            @click="nav = false"
          >
            <component :is="p.icon" :size="18" aria-hidden="true" />{{ p.title }}
          </RouterLink>
        </template>
      </nav>
      <svg class="waves" aria-hidden="true" viewBox="0 0 210 120">
        <path
          v-for="i in 20"
          :key="i"
          :d="
            'M-1 ' +
            (28 + i * 3) +
            ' C80 ' +
            (8 + i * 6) +
            ' 124 ' +
            (160 - i * 4) +
            ' 218 ' +
            (28 + i * 3)
          "
          fill="none"
          stroke="currentColor"
          :stroke-opacity="0.07 + i * 0.004"
        />
      </svg>
      <div class="profile">
        <b>{{ session.admin ? '管' : '阅' }}</b>
        <div>
          {{ user.username }}<small>{{ session.admin ? '运营管理员' : '只读用户' }}</small>
        </div>
        <button aria-label="退出登录" title="退出登录" class="icon" @click="exit">
          <LogOut :size="18" />
        </button>
      </div>
    </aside>
    <div class="work">
      <header class="topbar">
        <button aria-label="打开菜单" class="mobile icon" :aria-expanded="nav" @click="nav = true">
          <Menu />
        </button>
        <Brand class="mobile-brand" />
        <div class="crumb">
          <span>{{ current?.section }}</span><ChevronRight :size="14" />{{ current?.title }}
        </div>
        <span class="env">离线模拟</span>
        <form role="search" class="quick" @submit.prevent="find">
          <Search :size="16" aria-hidden="true" />
          <input
            ref="search"
            v-model="term"
            maxlength="40"
            name="account-search"
            type="search"
            aria-label="全局搜索账户"
            placeholder="搜索账户…"
            autocomplete="off"
          /><kbd>⌘ K</kbd>
        </form>
      </header>
      <main id="workspace" ref="workspace" tabindex="-1">
        <div class="page-heading">
          <h1>{{ current?.title }}</h1>
          <div id="page-tools"></div>
        </div>
        <RouterView v-if="allowed && current" v-slot="{ Component }">
          <component :is="Component" :key="current.id" :page="current.id" :admin="session.admin" />
        </RouterView>
      </main>
    </div>
  </div>
</template>
