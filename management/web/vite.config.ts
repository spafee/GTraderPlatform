import { defineConfig } from 'vitest/config'
import vue from '@vitejs/plugin-vue'
export default defineConfig({
  plugins: [vue()],
  server: { host: '127.0.0.1', proxy: { '/api': { target: 'http://127.0.0.1:8080', ws: true } } },
  build: {
    rollupOptions: {
      output: {
        onlyExplicitManualChunks: true,
        manualChunks(id) {
          if (id.includes('/node_modules/zrender/')) return 'chart-renderer'
          if (id.includes('/node_modules/vxe-table/es/locale/')) return 'grid-ui'
          if (id.includes('/node_modules/vxe-table/') && !id.endsWith('.css')) return 'grid'
          if (id.includes('/node_modules/@vxe-ui/core/')) return 'grid-ui'
          if (id.includes('/node_modules/xe-utils/')) return 'grid-utils'
        },
      },
    },
  },
  test: { environment: 'jsdom', include: ['src/**/*.test.ts', 'src/**/*.spec.ts'] },
})
