import type { Page } from '@playwright/test'

export async function fillPreopen(page: Page) {
  const input = {
    trader: 'T01',
    account: '931002',
    contract: 'IF2701',
    price: '4000',
    day: '2026-12-25',
    at: '2026-12-25T10:00:00+08:00',
  }
  for (const [label, v] of Object.entries({
    交易员: input.trader,
    子账户: input.account,
    合约: input.contract,
    试算价格: input.price,
    交易日: input.day,
    '拟交易时刻（北京时间）': '2026-12-25T10:00',
  })) {
    await page.getByLabel(label, { exact: true }).fill(v)
  }
  return input
}
