import { standard, type Layout, type SavedView, type ViewSettings } from './tableView'
import { computed, shallowRef, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import type { Portfolio, PortfolioView, Sort, PortfolioRow } from '../types'
import { useSession } from '../session'
import { useRead } from '../useRead'
import { downloadFile } from '../shared/download'
import { errorText } from '../api'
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
  const session = useSession()
  const canReadRun = computed(() => {
    const user = session.user
    return (
      user?.dataProfile === 'runtime' &&
      !!user.businessDay &&
      !user.runAccount &&
      user.allAccounts &&
      session.can('accounts.read') &&
      session.can('trades.read') &&
      session.can('funds.read') &&
      user.role !== 'operator'
    )
  })
  // Existing links from the directory carry only an id and always target
  // a management account. Runtime drill-downs explicitly include the source.
  const runtime = computed(
    () =>
      canReadRun.value &&
      param('portfolio') !== 'management' &&
      (!param('id') || param('portfolio') === 'run'),
  )
  const source = computed(() => (canReadRun.value ? (runtime.value ? 'run' : 'management') : undefined))
  function changeSource(value: string) {
    return router.replace({ name: view, query: { portfolio: value } })
  }
  const accountID = computed(() => (view === 'accounts' ? param('id') : ''))
  const query = computed(() =>
    (view === 'accounts' || view === 'risk' || (runtime.value && view === 'stats')) && !accountID.value
      ? param('q')
      : '',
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
    get: () =>
      view === 'risk' && (runtime.value ? param('alert') === 'true' : param('alert') !== 'false'),
    set: (value: boolean) => {
      void apply({ alert: String(value) })
    },
  })
  const keyword = computed(() => accountID.value || query.value)
  function find(value: string) {
    return apply({ portfolio: source.value, id: undefined, q: value.trim() || undefined })
  }
  const columns = shallowRef(standard(view).columns)
  const viewPath = computed(() =>
    view === 'home'
      ? ''
      : '/api/account-view?view=' + view + '&source=' + (runtime.value ? 'run' : 'management'),
  )
  const preferences = useRead<SavedView>(viewPath)
  const settings = computed<ViewSettings>(() => ({
    columns: columns.value,
    sort: sort.value,
    dir: dir.value,
    size: size.value,
    q: query.value,
    group: group.value,
    status: status.value,
    alert: alertOnly.value,
  }))
  function setLayout(layout: Layout) {
    columns.value = [...layout.columns]
    sort.value = layout.sort
    dir.value = layout.dir
    size.value = layout.size
    current.value = 1
  }
  // Switching data sources discards the previous layout synchronously.
  // An in-flight read must not undo a later sort or pagination choice.
  let interacted = false
  let reloadLayout = false
  function reloadAfterConflict() {
    reloadLayout = true
    preferences.refresh()
  }
  watch(
    viewPath,
    () => {
      setLayout(standard(view))
      interacted = false
      reloadLayout = false
    },
    { flush: 'sync' },
  )
  watch(
    [sort, dir, size, current],
    () => {
      interacted = true
    },
    { flush: 'sync' },
  )
  watch(preferences.data, (value) => {
    if (!value) return
    if (reloadLayout) {
      reloadLayout = false
      setLayout(value.settings ?? standard(view))
    } else if (value.settings && !interacted) setLayout(value.settings)
  })
  function useSaved() {
    const saved = preferences.data.value?.settings
    if (!saved) return
    setLayout(saved)
    selectedID.value = ''
    return router.replace({
      name: view,
      query: {
        portfolio: source.value,
        q: saved.q || undefined,
        group: saved.group || undefined,
        status: saved.status || undefined,
        alert: view === 'risk' ? String(saved.alert) : undefined,
      },
    })
  }
  function savedView(value: SavedView) {
    interacted = true
    preferences.data.value = value
    setLayout(value.settings ?? standard(view))
  }
  const exporting = shallowRef(false)
  const search = computed(() =>
    new URLSearchParams({
      ...(runtime.value ? { portfolio: 'run' } : {}),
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
  const { data, refresh, error } = useRead<Portfolio<PortfolioRow>>(
    computed(() => '/api/accounts?' + search.value),
  )
  watch(
    runtime,
    () => {
      selectedID.value = ''
    },
    { flush: 'sync' },
  )
  const selected = computed(
    () => data.value?.items.find((r) => r.id === selectedID.value) ?? data.value?.items[0],
  )
  function reset() {
    current.value = 1
    return router.replace({ name: view, query: { portfolio: source.value } })
  }
  watch(
    [runtime, accountID, query, group, status, size, alertOnly],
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
  function open(r: PortfolioRow) {
    if (view === 'accounts') selectedID.value = r.id
    else router.push({ name: 'accounts', query: { id: r.id, portfolio: source.value } })
  }
  async function download() {
    if (exporting.value || !data.value) return
    exporting.value = true
    try {
      await downloadFile(
        '/api/accounts/export?' + search.value + '&revision=' + encodeURIComponent(data.value.revision),
        runtime.value ? '交易编号明细-原始最小单位.csv' : '内部账户明细-CNY.csv',
      )
    } catch (err) {
      ElMessage.error(errorText(err))
    } finally {
      exporting.value = false
    }
  }
  return {
    columns,
    settings,
    preferences,
    reloadAfterConflict,
    viewPath,
    useSaved,
    savedView,
    runtime,
    canReadRun,
    changeSource,
    source,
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
