import { onMounted, onUnmounted, ref } from 'vue'

// One-way refresh notifications only. All business queries retain the
// authenticated HTTP client's scope and cancellation behavior.
export function useLiveRefresh(refresh: () => void) {
  const connected = ref(false)
  const lastTick = ref('')
  let ws: WebSocket | undefined
  let timer: ReturnType<typeof setTimeout> | undefined
  let stopped = false
  function reload() {
    if (
      !document.hidden &&
      !document.querySelector(
        '.el-overlay:not([style*="display: none"]) .el-dialog,.el-overlay:not([style*="display: none"]) .el-drawer',
      ) &&
      navigator.onLine
    )
      refresh()
  }
  function open() {
    if (stopped || document.hidden || ws) return
    const target = new URL('/api/live', location.href)
    target.protocol = location.protocol === 'https:' ? 'wss:' : 'ws:'
    const next = new WebSocket(target)
    ws = next
    next.onopen = () => {
      if (ws === next) connected.value = true
    }
    next.onmessage = (event) => {
      if (ws !== next) return
      lastTick.value = String(event.data)
      reload()
    }
    next.onclose = (e) => {
      if (ws !== next) return
      connected.value = false
      ws = undefined
      if (e.code === 1008) window.dispatchEvent(new Event('manager:expired'))
      else if (!stopped) timer = setTimeout(open, 4000)
    }
  }
  function close() {
    clearTimeout(timer)
    const old = ws
    ws = undefined
    old?.close()
    connected.value = false
  }
  function visibility() {
    if (document.hidden) close()
    else {
      open()
      reload()
    }
  }
  onMounted(() => {
    open()
    document.addEventListener('visibilitychange', visibility)
  })
  onUnmounted(() => {
    stopped = true
    close()
    document.removeEventListener('visibilitychange', visibility)
  })
  return { connected, lastTick }
}
