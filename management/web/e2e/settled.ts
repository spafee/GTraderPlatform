import { firstLoginApi } from './login'
import { expect, request, type Page, type APIRequestContext } from '@playwright/test'

export async function releasePost(ctx: APIRequestContext, path: string, body: object) {
  const reply = await ctx.post('/api/' + path, { headers: { 'X-GTrader-Request': '1' }, data: body })
  expect(reply.status(), path + ' ' + (await reply.text()).slice(0, 160)).toBe(200)
  return reply.json()
}
export async function createReleaseUser(page: Page, username: string, extra: string[] = []) {
  const role = '结算复核' + username,
    group = '核账' + username,
    reason = '离线结算流程'
  const password = 'Simulation-Check879'
  for (const [key, body] of [
    [
      'roles',
      {
        name: role,
        permissions: [
          'accounts.read',
          'funds.read',
          'trades.read',
          'settlement.read',
          'review',
          ...extra,
        ],
      },
    ],
    ['groups', { name: group, role, allAccounts: true }],
    ['users', { username, group, password, enabled: true }],
  ] as const)
    await releasePost(page.request, 'access/' + key, { ...body, reason })
  return { username, password }
}
export async function seedSettlement(page: Page, day = '2026-12-25') {
  const credentials = await createReleaseUser(page, 'rollcheck')
  const ctx = await request.newContext({ baseURL: new URL(page.url()).origin })
  try {
    await firstLoginApi(ctx, credentials)
    const reason = '核对日切资金结转前的权威凭证'
    const { evidence } = await releasePost(page.request, 'platform/capture', { day, reason })
    const terms = { day, reason, cutoff: evidence.cutoff, generation: evidence.generation }
    const { id } = await releasePost(page.request, 'release/request', terms)
    await releasePost(ctx, 'release/review', { ...terms, id, approve: true })
    const result = await releasePost(page.request, 'release/submit', { ...terms, id })
    expect(result.state).toBe('confirmed')
  } finally {
    await ctx.dispose()
  }
}
