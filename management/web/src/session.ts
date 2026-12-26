import { defineStore } from 'pinia'
import { computed, shallowRef } from 'vue'
import { api, ApiError, errorText, renewSession } from './api'
import type { User } from './types'

export const useSession = defineStore('session', () => {
  const user = shallowRef<User | null>(null)
  const admin = computed(() => user.value?.role === 'admin')
  const checking = shallowRef(true)
  const message = shallowRef('')
  function clear(reason = '') {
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
  async function login(username: string, password: string) {
    clear()
    try {
      user.value = await api<User>('/api/login', {
        method: 'POST',
        body: JSON.stringify({ username, password }),
      })
    } catch (err) {
      message.value = errorText(err)
    }
  }
  async function logout() {
    try {
      await api('/api/logout', { method: 'POST', body: '{}' })
      clear()
    } catch (error) {
      clear('已关闭工作台，服务端退出状态待核实')
      throw error
    }
  }
  return { user, admin, checking, message, expired, restore, login, logout }
})
