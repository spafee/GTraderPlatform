import { shallowRef, watch, type Ref } from 'vue'
import { api, ApiError, errorText } from './api'

// Change of market, query, or route invalidates the previous response immediately.
export function useRead<T>(url: Readonly<Ref<string>>, live = false, timeoutMs = 0) {
  const data = shallowRef<T>()
  const error = shallowRef('')
  const errorStatus = shallowRef<number>()
  const refreshID = shallowRef(0)
  function refresh() {
    refreshID.value++
  }
  watch(
    [url, refreshID],
    async ([path], previous, onCleanup) => {
      const controller = new AbortController()
      const { signal } = controller
      onCleanup(() => controller.abort())
      if (!live || previous?.[0] !== path) data.value = undefined
      error.value = ''
      errorStatus.value = undefined
      if (!path) return
      const timeout =
        timeoutMs > 0
          ? window.setTimeout(() => {
              controller.abort()
              data.value = undefined
              error.value = '读取超时，请重新核对'
            }, timeoutMs)
          : undefined
      if (timeout !== undefined) onCleanup(() => window.clearTimeout(timeout))
      try {
        const result = await api<T>(path, { signal })
        if (!signal.aborted) data.value = result
      } catch (err) {
        if (!signal.aborted) {
          data.value = undefined
          if (err instanceof ApiError) errorStatus.value = err.status
          error.value = errorText(err)
        }
      } finally {
        if (timeout !== undefined) window.clearTimeout(timeout)
      }
    },
    { immediate: true },
  )
  return { data, error, errorStatus, refresh }
}
