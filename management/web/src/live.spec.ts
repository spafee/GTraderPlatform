import { afterEach, expect, it, vi } from 'vitest'
import { createApp, h, nextTick, ref, effectScope } from 'vue'
import { useRead } from './useRead'
import { useLiveRefresh } from './live'

class Socket {
  static made: Socket[] = []
  closed = false
  constructor(readonly url: URL) {
    Socket.made.push(this)
  }
  onopen?: () => void
  onmessage?: (event: { data: string }) => void
  onclose?: (event: { code: number }) => void
  close() {
    this.closed = true
  }
}
afterEach(() => {
  vi.unstubAllGlobals()
  vi.useRealTimers()
  vi.restoreAllMocks()
  document.body.replaceChildren()
  Socket.made = []
})
it('suspends notifications when hidden or editing, and only reconnects with an active session', async () => {
  vi.useFakeTimers()
  vi.stubGlobal('WebSocket', Socket)
  const changed = vi.fn(),
    expired = vi.fn()
  window.addEventListener('manager:expired', expired)
  const visibility = vi.spyOn(document, 'hidden', 'get').mockReturnValue(false)
  const app = createApp({
    setup() {
      const { connected } = useLiveRefresh(changed)
      return () => h('span', String(connected.value))
    },
  })
  const el = document.createElement('div')
  app.mount(el)
  try {
    const first = Socket.made[0]!
    expect(first.url.pathname).toBe('/api/live')
    first.onopen?.()
    await nextTick()
    expect(el.textContent).toBe('true')
    document.body.innerHTML = '<div class="el-overlay"><div class="el-dialog"></div></div>'
    first.onmessage?.({ data: '2026-12-25T00:00:00Z' })
    expect(changed).not.toHaveBeenCalled()
    document.body.replaceChildren()
    first.onmessage?.({ data: '2026-12-25T00:00:05Z' })
    expect(changed).toHaveBeenCalledTimes(1)
    visibility.mockReturnValue(true)
    document.dispatchEvent(new Event('visibilitychange'))
    expect(first.closed).toBe(true)
    visibility.mockReturnValue(false)
    document.dispatchEvent(new Event('visibilitychange'))
    expect(changed).toHaveBeenCalledTimes(2)
    first.onclose?.({ code: 1008 })
    expect(expired).not.toHaveBeenCalled()
    Socket.made[1]!.onclose?.({ code: 1006 })
    vi.advanceTimersByTime(4001)
    expect(Socket.made).toHaveLength(3)
    Socket.made[2]!.onclose?.({ code: 1008 })
    expect(expired).toHaveBeenCalledOnce()
    vi.advanceTimersByTime(5000)
    expect(Socket.made).toHaveLength(3)
  } finally {
    app.unmount()
    window.removeEventListener('manager:expired', expired)
  }
})
it('keeps a snapshot for the same scope only and rejects stale replies', async () => {
  const pending: Array<(v: Response) => void> = []
  vi.stubGlobal('fetch', () => new Promise<Response>((resolve) => pending.push(resolve)))
  const path = ref('/api/trading?day=2026-12-25')
  const scope = effectScope()
  const read = scope.run(() => useRead<{ id: number }>(path, true))!
  try {
    pending[0]!(Response.json({ id: 1 }))
    await vi.waitFor(() => expect(read.data.value?.id).toBe(1))
    read.refresh()
    await nextTick()
    expect(read.data.value?.id).toBe(1)
    path.value = '/api/trading?day=2026-12-24'
    await nextTick()
    expect(read.data.value).toBeUndefined()
    pending[2]!(Response.json({ id: 3 }))
    await vi.waitFor(() => expect(read.data.value?.id).toBe(3))
    pending[1]!(Response.json({ id: 2 }))
    await new Promise((resolve) => setTimeout(resolve, 5))
    expect(read.data.value?.id).toBe(3)
    read.refresh()
    await nextTick()
    pending[3]!(Response.json({ error: '无权限' }, { status: 403 }))
    await vi.waitFor(() => expect(read.error.value).toBeTruthy())
    expect(read.data.value).toBeUndefined()
  } finally {
    scope.stop()
  }
})
