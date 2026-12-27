import { shallowRef, watch } from 'vue'
import { api, errorText } from '../api'
import type { Request, Result } from './model'

export function useReportQuery() {
  const applied = shallowRef<Request>()
  const result = shallowRef<Result>()
  const error = shallowRef('')
  watch(
    applied,
    async (request, _, onCleanup) => {
      result.value = undefined
      error.value = ''
      if (!request) return
      const controller = new AbortController()
      const { signal } = controller
      onCleanup(() => controller.abort())
      try {
        const data = await api<Result>('/api/reports/query', {
          method: 'POST',
          body: JSON.stringify({ ...request, size: 20 }),
          signal,
        })
        if (signal.aborted) return
        if (
          !data.revision ||
          data.page !== request.page ||
          (request.revision && request.revision !== data.revision)
        )
          throw new Error('报表版本或页码不一致，请重新查询')
        result.value = data
      } catch (e) {
        if (!signal.aborted) error.value = errorText(e)
      }
    },
    { flush: 'sync' },
  )
  return { applied, result, error }
}
