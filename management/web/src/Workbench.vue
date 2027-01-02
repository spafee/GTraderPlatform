<script setup lang="ts">
import { computed, shallowRef, watch, onMounted, onUnmounted, nextTick } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import { Search, KeyRound, LogOut, ChevronRight, Menu, X } from '@lucide/vue'
import { ElMessage } from 'element-plus'
import type { User } from './types'
import { useSession } from './session'
import { errorText } from './api'
import { pages } from './navigation'
import SettledBatch from './trading/SettledBatch.vue'
import ArchiveEvents from './trading/ArchiveEvents.vue'
import UatOrders from './trading/UatOrders.vue'
import FactorForm from './access/FactorForm.vue'
import PasswordForm from './access/PasswordForm.vue'
import RunRecords from './RunRecords.vue'
import TelemetryPanel from './monitor/TelemetryPanel.vue'
import Brand from './Brand.vue'
const props = defineProps<{ user: User }>()
const archiveHost = shallowRef(props.user.archiveHosts?.[0] ?? '')
const route = useRoute()
const router = useRouter()
const session = useSession()
const passwordOpen = shallowRef(false)
const factorOpen = shallowRef(false)
function openSecurity() {
  factorOpen.value = false
  passwordOpen.value = true
}
const changing = shallowRef(false)
const nav = shallowRef(false)
const navigation = shallowRef<HTMLElement>()
function revealActive() {
  const area = navigation.value
  const item = area?.querySelector<HTMLElement>('[aria-current="page"]')
  if (!area || !item) return
  const bounds = area.getBoundingClientRect(),
    target = item.getBoundingClientRect()
  if (target.top < bounds.top || target.bottom > bounds.bottom)
    area.scrollTop += target.top - bounds.top - (area.clientHeight - target.height) / 2
}
watch(nav, (opened) => {
  if (opened) void nextTick(revealActive)
})
const term = shallowRef('')
const search = shallowRef<HTMLInputElement>()
const runtime = computed(() => session.user?.dataProfile === 'runtime')
const archiveHosts = computed(() =>
  runtime.value && session.admin && !props.user.runAccount ? props.user.archiveHosts : undefined,
)
const runPages = ['home', 'accounts', 'funds', 'trading']
const current = computed(() => pages.find((p) => p.id === route.name))
// A single-account login has no management ledger or directory privileges.
const accountOnly = computed(() => runtime.value && session.user?.runAccount)
function pageAllowed(p: (typeof pages)[number]) {
  if (runtime.value && session.admin) return true
  if (runtime.value && (session.user?.runAccount || session.user?.role === 'viewer')) {
    if (runPages.includes(p.id)) return ['accounts.read', 'funds.read', 'trades.read'].every(session.can)
    return ['monitor', 'audit', 'access'].includes(p.id) && session.can(p.permission)
  }
  if (p.id === 'approvals') return session.can('accounts.read') || session.can('monitor.read')
  if (p.id === 'reports' && !session.can('accounts.read')) return false
  if (!session.can(p.permission)) return false
  if (['release', 'rollover'].includes(p.id) && !session.user?.allAccounts) return false
  if (['release', 'rollover', 'trial'].includes(p.id))
    return ['accounts.read', 'funds.read', 'trades.read'].every(session.can)
  return true
}
const entries = computed(() => pages.filter(pageAllowed))
const sections = computed(() => [...new Set(entries.value.map((p) => p.section))])
const allowed = computed(() => !!current.value && pageAllowed(current.value))
const operator = computed(() =>
  session.admin ? '运营管理员' : session.user?.role === 'operator' ? '业务操作员' : '只读用户',
)
const editable = computed(() => {
  const id = current.value?.id
  if (id === 'parameters') return session.can('system.write')
  if (id === 'reference' || id === 'calendar') return session.can('reference.write')
  if (id === 'funds')
    return session.can('funds.write') || session.can('funds.submit') || session.can('review')
  if (id === 'reconcile') return session.can('funds.write')
  if (id === 'mandates') return session.can('mandates.write')
  if (id === 'rates') return session.can('rates.write')
  if (id === 'directory' || id === 'accounts') return session.can('accounts.write')
  return session.admin
})
watch(
  [current, allowed],
  ([p, visible]) => {
    nav.value = false
    void nextTick(revealActive)
    document.title = (p?.title ?? '管理工作台') + ' · GTrader Manager'
    if (p && !visible && entries.value.length) router.replace({ name: entries.value[0].id })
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
function openMenu() {
  nav.value = false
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
      <nav ref="navigation" aria-label="主要导航">
        <template v-for="section in sections" :key="section">
          <h2>{{ section }}</h2>
          <RouterLink
            v-for="p in entries.filter((item) => item.section === section)"
            :key="p.id"
            :to="{ name: p.id }"
            @click="openMenu"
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
        <b>{{ operator[0] }}</b>
        <div>
          {{ user.username }}<small>{{ operator }}</small>
        </div>
        <button aria-label="修改密码" title="修改密码与动态口令" class="icon" @click="openSecurity">
          <KeyRound :size="18" />
        </button>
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
        <form v-if="session.can('accounts.read')" role="search" class="quick" @submit.prevent="find">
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
        <p v-if="!entries.length" class="panel loading" role="status">
          当前角色没有可用页面，请联系管理员分配查询权限。
        </p>
        <div v-if="allowed" class="page-heading">
          <h1>{{ current?.title }}</h1>
          <div id="page-tools">
            <ArchiveEvents
              v-if="current?.id === 'trading' && archiveHosts?.length"
              v-model:host="archiveHost"
              :hosts="archiveHosts"
            />
            <UatOrders v-if="current?.id === 'trading' && session.admin && user.uatOrders" />
          </div>
        </div>
        <SettledBatch
          v-if="
            allowed &&
            current &&
            user.autoSettlement &&
            archiveHosts?.length &&
            ['accounts', 'funds', 'trading', 'settlement'].includes(current.id)
          "
          v-model:host="archiveHost"
          :hosts="archiveHosts"
          :page="current.id"
        />
        <RunRecords
          v-if="
            allowed &&
            current &&
            runPages.includes(current.id) &&
            (accountOnly || (runtime && !user.businessDay))
          "
          :key="current.id"
          :page="current.id"
        />
        <section
          v-else-if="
            allowed &&
            current &&
            runtime &&
            !user.businessDay &&
            !['access', 'audit', 'monitor'].includes(current.id)
          "
          class="panel loading"
          role="status"
        >
          暂无已确认的交易日，已暂停办理。请在运行监控核对。
        </section>
        <TelemetryPanel
          v-else-if="allowed && runtime && current?.id === 'monitor' && !session.user?.businessDay"
        />
        <RouterView v-else-if="allowed && current" v-slot="{ Component }">
          <component
            :is="Component"
            :key="current.id"
            :page="current.id"
            :admin="editable"
            v-bind="
              ['reference', 'calendar'].includes(current.id)
                ? { exportable: session.can('reference.export') }
                : {}
            "
          />
        </RouterView>
      </main>
    </div>
  </div>
  <el-dialog
    v-if="passwordOpen"
    v-model="passwordOpen"
    :title="factorOpen ? '动态口令' : '修改登录密码'"
    width="min(430px,94vw)"
    :close-on-click-modal="false"
    :show-close="!changing"
    :close-on-press-escape="!changing"
  >
    <FactorForm v-if="factorOpen" v-model:busy="changing" @cancel="factorOpen = false" />
    <template v-else>
      <el-button link type="primary" :disabled="changing" @click="factorOpen = true"
        >设置动态口令</el-button
      >
      <PasswordForm v-model:busy="changing" @cancel="passwordOpen = false" />
    </template>
  </el-dialog>
</template>
