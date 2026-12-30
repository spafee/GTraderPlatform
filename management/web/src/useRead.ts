import { shallowRef, watch, type Ref } from 'vue'
import { api, errorText } from './api'

// Change of market, query, or route invalidates the previous response immediately.
export function useRead<T>(url: Readonly<Ref<string>>, live = false, timeoutMs = 0) {
  const data = shallowRef<T>()
  const error = shallowRef('')
  const refreshID = shallowRef(0)
  function refresh() {
    refreshID.value++
  }
  watch(
    [url, refreshID],
    async ([path], previous, onCleanup) => {
      const controller = new AbortController()
      const { signal } = controller
      if (!live || previous?.[0] !== path) data.value = undefined
      error.value = ''
      if (!path) return
      const timer = timeoutMs
        ? window.setTimeout(() => {
            controller.abort()
            data.value = undefined
            error.value = '读取超时，请重新核对'
          }, timeoutMs)
        : undefined
      onCleanup(() => {
        controller.abort()
        window.clearTimeout(timer)
      })
      try {
        const result = await api<T>(path, { signal })
        if (!signal.aborted) data.value = result
      } catch (err) {
        if (!signal.aborted) {
          data.value = undefined
          error.value = errorText(err)
        }
      } finally {
        window.clearTimeout(timer)
      }
    },
    { immediate: true },
  )
  return { data, error, refresh }
}
