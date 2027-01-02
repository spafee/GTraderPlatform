import { defineStore } from 'pinia'
import { computed, shallowRef } from 'vue'
import { api, ApiError, errorText, renewSession } from './api'
import { permitted } from './permissions'
import type { User } from './types'

export const useSession = defineStore('session', () => {
  const user = shallowRef<User | null>(null)
  const admin = computed(() => user.value?.role === 'admin' && !user.value.mustChangePassword)
  const can = (permission: string) => permitted(user.value, permission)
  const channel =
    typeof BroadcastChannel !== 'undefined' ? new BroadcastChannel('manager-session') : undefined
  // Never share identity data, tokens or permissions across tabs.
  if (channel)
    channel.onmessage = () => {
      if (user.value) clear('管理会话已切换，请重新登录')
    }
  let syncing = false
  async function revalidate() {
    const active = user.value
    if (!active || syncing || document.hidden) return
    syncing = true
    try {
      const next = await api<User>('/api/me')
      if (user.value === active && JSON.stringify(next) !== JSON.stringify(active))
        clear('管理权限已变化，请重新登录')
    } catch (err) {
      if (user.value === active) clear(errorText(err))
    } finally {
      syncing = false
    }
  }
  const checking = shallowRef(true)
  const message = shallowRef('')
  const passwordUpdated = shallowRef(false)
  function clear(reason = '') {
    passwordUpdated.value = false
    renewSession()
    user.value = null
    message.value = reason
  }
  function expired() {
    clear(user.value ? '会话已过期，请重新登录' : '')
  }
  async function restore() {
    try {
      user.value = await api<User>('/api/me')
    } catch (err) {
      if (!(err instanceof ApiError && err.status === 401)) message.value = errorText(err)
    } finally {
      checking.value = false
    }
  }
  async function login(username: string, password: string, code = '') {
    clear()
    try {
      user.value = await api<User>('/api/login', {
        method: 'POST',
        body: JSON.stringify({ username, password, code: code || undefined }),
      })
      channel?.postMessage('changed')
    } catch (err) {
      message.value = errorText(err)
    }
  }
  function factorChanged(enabled: boolean) {
    clear(enabled ? '动态口令已启用，请等待新口令后重新登录' : '动态口令已停用，请重新登录')
    channel?.postMessage('changed')
  }
  function passwordChanged() {
    clear()
    passwordUpdated.value = true
    channel?.postMessage('changed')
  }
  async function logout() {
    try {
      await api('/api/logout', { method: 'POST', body: '{}' })
      clear()
      channel?.postMessage('changed')
    } catch (error) {
      clear('已关闭工作台，服务端退出状态待核实')
      throw error
    }
  }
  return {
    user,
    admin,
    can,
    revalidate,
    checking,
    message,
    expired,
    restore,
    login,
    logout,
    factorChanged,
    passwordChanged,
    passwordUpdated,
  }
})
