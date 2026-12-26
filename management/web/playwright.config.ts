import { defineConfig } from '@playwright/test'
const baseURL = process.env.MANAGER_E2E_URL
if (!baseURL || !/^http:\/\/127\.0\.0\.1:\d+$/.test(baseURL))
  throw new Error('通过 Go 的 TestBrowser 启动隔离测试')
export default defineConfig({
  testDir: 'e2e',
  workers: 1,
  timeout: 25000,
  reporter: 'list',
  use: {
    baseURL,
    locale: 'zh-CN',
    viewport: { width: 1440, height: 960 },
    launchOptions: { executablePath: process.env.MANAGER_CHROME },
    screenshot: 'only-on-failure',
    actionTimeout: 4500,
  },
})
