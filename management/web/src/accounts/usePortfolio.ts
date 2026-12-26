import { computed, shallowRef, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import type { Portfolio, PortfolioView, Sort, Account } from '../types'
import { useRead } from '../useRead'
import { request, errorText } from '../api'
import { ElMessage } from 'element-plus'

export function usePortfolio(view: PortfolioView) {
  const route = useRoute(),
    router = useRouter()
  const sort = shallowRef<Sort>(view === 'risk' ? 'risk' : 'equity')
  const dir = shallowRef<'asc' | 'desc'>('desc')
  const current = shallowRef(1),
    size = shallowRef(view === 'home' ? 8 : 20),
    days = shallowRef(view === 'home' || view === 'stats' ? 30 : 0)
  const selectedID = shallowRef('')
  function param(name: string) {
    const value = route.name === view ? route.query[name] : null
    return typeof value === 'string' ? value : ''
  }
  function apply(changes: Record<string, string | undefined>) {
    return router.replace({ name: view, query: { ...route.query, ...changes } })
  }
  const accountID = computed(() => (view === 'accounts' ? param('id') : ''))
  const query = computed(() =>
    (view === 'accounts' || view === 'risk') && !accountID.value ? param('q') : '',
  )
  const group = computed({
    get: () => (view === 'home' ? '' : param('group')),
    set: (value: string) => {
      void apply({ group: value || undefined })
    },
  })
  const status = computed({
    get: () => (view === 'accounts' ? param('status') : ''),
    set: (value: string) => {
      void apply({ status: value || undefined })
    },
  })
  const alertOnly = computed({
    get: () => view === 'risk' && param('alert') !== 'false',
    set: (value: boolean) => {
      void apply({ alert: value ? undefined : 'false' })
    },
  })
  const keyword = computed(() => accountID.value || query.value)
  function find(value: string) {
    return apply({ id: undefined, q: value.trim() || undefined })
  }
  const exporting = shallowRef(false)
  const search = computed(() =>
    new URLSearchParams({
      sort: sort.value,
      dir: dir.value,
      page: String(current.value),
      size: String(size.value),
      days: String(days.value),
      id: accountID.value,
      q: query.value,
      group: group.value,
      status: status.value,
      alert: String(alertOnly.value),
    }).toString(),
  )
  const { data, refresh, error } = useRead<Portfolio>(computed(() => '/api/accounts?' + search.value))
  const selected = computed(
    () => data.value?.items.find((r) => r.id === selectedID.value) ?? data.value?.items[0],
  )
  function reset() {
    current.value = 1
    return router.replace({ name: view })
  }
  watch(
    [accountID, query, group, status, size, alertOnly],
    () => {
      current.value = 1
    },
    { flush: 'sync' },
  )
  function sortBy(k: Sort) {
    dir.value =
      sort.value === k
        ? dir.value === 'desc'
          ? 'asc'
          : 'desc'
        : ['name', 'group', 'status', 'id'].includes(k)
          ? 'asc'
          : 'desc'
    sort.value = k
    current.value = 1
  }
  function open(r: Account) {
    if (view === 'accounts') selectedID.value = r.id
    else router.push({ name: 'accounts', query: { id: r.id } })
  }
  async function download() {
    if (exporting.value || !data.value) return
    exporting.value = true
    try {
      const res = await request(
        '/api/accounts/export?' + search.value + '&revision=' + encodeURIComponent(data.value.revision),
      )
      const href = URL.createObjectURL(await res.blob())
      const link = document.createElement('a')
      link.href = href
      link.download = '模拟账户明细-CNY.csv'
      link.click()
      setTimeout(() => URL.revokeObjectURL(href), 30000)
    } catch (err) {
      ElMessage.error(errorText(err))
    } finally {
      exporting.value = false
    }
  }
  return {
    data,
    error,
    refresh,
    keyword,
    find,
    status,
    group,
    selectedID,
    selected,
    alertOnly,
    sort,
    dir,
    current,
    size,
    days,
    sortBy,
    reset,
    open,
    download,
    exporting,
  }
}
