let sessionEpoch = 0
export const renewSession = () => {
  sessionEpoch++
}
export class ApiError extends Error {
  constructor(
    message: string,
    readonly status: number,
    readonly requestId = '',
  ) {
    super(message)
  }
}
export async function request(path: string, init: RequestInit = {}) {
  if (!path.startsWith('/api/')) throw new Error('仅支持同源管理接口')
  const epoch = sessionEpoch
  const headers = new Headers(init.headers)
  if (init.body) headers.set('Content-Type', 'application/json')
  headers.set('X-GTrader-Request', '1')
  let response: Response
  try {
    response = await fetch(path, {
      ...init,
      headers,
      credentials: 'same-origin',
      mode: 'same-origin',
      redirect: 'error',
      cache: 'no-store',
    })
  } catch (err) {
    if (init.signal?.aborted) throw err
    throw new ApiError(
      init.body ? '连接中断，操作结果未知，请先核对记录' : '无法连接管理服务，请检查连接',
      0,
    )
  }
  if (epoch !== sessionEpoch) throw new DOMException('会话已切换', 'AbortError')
  if (!response.ok) {
    if (response.status === 401 && path !== '/api/login')
      window.dispatchEvent(new Event('manager:expired'))
    const payload = await response.json().catch(() => null)
    throw new ApiError(
      typeof payload?.error === 'string' ? payload.error : '管理服务请求失败',
      response.status,
      response.headers.get('X-Request-ID') || '',
    )
  }
  return response
}
export async function api<T>(path: string, init?: RequestInit): Promise<T> {
  const epoch = sessionEpoch
  const payload = await (await request(path, init)).json()
  if (epoch !== sessionEpoch) throw new DOMException('会话已切换', 'AbortError')
  return payload
}
export function errorText(e: unknown) {
  if (e instanceof ApiError && e.requestId) return e.message + ' · 请求号 ' + e.requestId
  return e instanceof Error ? e.message : '请求失败，请稍后重试'
}
