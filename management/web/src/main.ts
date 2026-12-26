import { createApp } from 'vue'
import { createPinia } from 'pinia'
import { createRouter, createWebHashHistory } from 'vue-router'
import {
  ElButton,
  ElCheckbox,
  ElDialog,
  ElDrawer,
  ElInput,
  ElOption,
  ElPagination,
  ElSelect,
  provideGlobalConfig,
} from 'element-plus'
import zhCn from 'element-plus/es/locale/lang/zh-cn'
import 'element-plus/dist/index.css'
import 'vxe-table/es/style.css'
import './style.css'
import App from './App.vue'
import { pages } from './navigation'
const router = createRouter({
  history: createWebHashHistory(),
  routes: [
    ...pages.map(({ id, title }) => ({
      name: id,
      path: '/' + id,
      meta: { title },
      component:
        id === 'audit'
          ? () => import('./AuditLog.vue')
          : ['home', 'stats', 'risk', 'accounts'].includes(id)
            ? () => import('./PortfolioPage.vue')
            : () => import('./operations/Operations.vue'),
    })),
    { path: '/:pathMatch(.*)*', redirect: '/home' },
  ],
  scrollBehavior: () => ({ top: 0 }),
})
const app = createApp(App)
provideGlobalConfig({ locale: zhCn }, app, true)
for (const component of [
  ElButton,
  ElCheckbox,
  ElDialog,
  ElDrawer,
  ElInput,
  ElOption,
  ElPagination,
  ElSelect,
])
  app.use(component)
app.use(createPinia()).use(router).mount('#app')
