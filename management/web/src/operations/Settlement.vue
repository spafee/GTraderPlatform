<script setup lang="ts">
import BusinessRows from '../BusinessRows.vue'
import { computed, shallowRef } from 'vue'
import { LockKeyhole, RefreshCw } from '@lucide/vue'
import { useSession } from '../session'
import { useRead } from '../useRead'

interface Candidate {
  market: string
  name: string
  timezone: string
  state: 'open' | 'closed' | ''
  riskAlert: string | null
  maxLots: string | null
  activeRisk?: string | null
  activeLots?: number | null
}
interface Readiness {
  parameterMarkets?: string[] | null
  day: string
  frozen: boolean
  items: Candidate[]
}
const session = useSession()
const canSettle = computed(() => ['accounts.read', 'funds.read', 'trades.read'].every(session.can))
const day = shallowRef(session.user?.businessDay ?? '2026-12-25')
const url = computed(() => (day.value ? '/api/ops/settlement?day=' + encodeURIComponent(day.value) : ''))
const { data, error, refresh } = useRead<Readiness>(url)
</script>

<template>
  <section class="panel">
    <div class="phead header">
      <h2>结算前检查</h2>
      <div class="toolbar">
        <label for="settle-date">查询日期</label>
        <el-input v-model="day" type="date" id="settle-date" class="day" />
        <el-button :icon="RefreshCw" aria-label="刷新结算检查" :disabled="!day" @click="refresh" />
      </div>
    </div>
    <div v-if="canSettle" class="toolbar" style="padding: 0 var(--pad) 12px">
      <RouterLink class="btn" :to="{ path: '/trial', query: { day } }">按范围试算</RouterLink>
      <template v-if="session.user?.allAccounts">
        <RouterLink class="btn primary" :to="{ path: '/release', query: { day } }">平台结算</RouterLink>
        <RouterLink
          v-if="session.can('rates.read')"
          class="btn"
          :to="{ path: '/rollover', query: { schedule: '1', families: '1', day } }"
          >主子账户结算</RouterLink
        >
        <RouterLink class="btn" to="/rollover">交易日切换</RouterLink>
        <RouterLink v-if="session.can('rates.read')" class="btn" to="/rollover?schedule=1&revisions=1"
          >结算更正</RouterLink
        >
      </template>
    </div>
    <div class="notice">
      <LockKeyhole :size="19" />
      <div>
        <strong>正式结算与切日已冻结</strong>
        <p v-if="data?.parameterMarkets?.length">
          仅显示已授权的市场参数 · {{ data.parameterMarkets.join('、') }}
        </p>
        <p>
          以下管理账簿缺少独立共享截止和回执，更改日期仅预览资料。SIMX 离线段请在平台结算中单独核账。
        </p>
      </div>
    </div>
    <div v-if="data && day === data.day" class="scroll">
      <table aria-label="各市场结算资料">
        <thead>
          <tr>
            <th>交易所</th>
            <th>名称</th>
            <th>市场时区</th>
            <th>日历</th>
            <th class="numeric">风险度预警线草稿</th>
            <th class="numeric">单笔手数上限草稿</th>
            <th class="numeric">模拟市场生效上限</th>
            <th class="numeric">模拟风险度预警线</th>
            <th>结算回执</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="item in data.items" :key="item.market">
            <td class="code">{{ item.market }}</td>
            <td>{{ item.name }}</td>
            <td>{{ item.timezone }}</td>
            <td :class="{ missing: !item.state }">
              {{ item.state === 'open' ? '交易日' : item.state === 'closed' ? '休市' : '未维护' }}
            </td>
            <td class="numeric num">{{ item.riskAlert == null ? '不可用' : item.riskAlert + '%' }}</td>
            <td class="numeric num">{{ item.maxLots == null ? '不可用' : item.maxLots + ' 手' }}</td>
            <td class="numeric num">
              {{
                item.activeLots == null
                  ? '未发布'
                  : item.activeLots === 0
                    ? '无额外上限'
                    : item.activeLots + ' 手'
              }}
            </td>
            <td class="numeric num">
              {{
                item.activeRisk == null
                  ? '未发布'
                  : item.activeRisk === '0'
                    ? '无额外预警线'
                    : item.activeRisk + '%'
              }}
            </td>
            <td class="muted">不可用</td>
          </tr>
        </tbody>
      </table>
    </div>
    <div v-else class="empty" role="status">{{ error || (day ? '正在查询…' : '请选择日期') }}</div>
    <p class="muted footnote">每个市场按查询日及之前最近的拟生效日读取草稿。平台实际生效参数不可用。</p>

    <BusinessRows page="settlement" :day="day" />
  </section>
</template>

<style scoped>
@import './table.css';
.header {
  flex-wrap: wrap;
  row-gap: 10px;
  padding-block: 12px;
}
.header .day {
  width: 150px;
}
.notice {
  display: flex;
  gap: 10px;
  line-height: 1.6;
  margin: 0 var(--pad) 16px;
  background: #fff7e8;
  border-radius: 8px;
  color: #88480c;
  padding: 13px 16px;
  font-size: 14px;
}
.notice svg {
  margin-top: 2px;
  flex-shrink: 0;
}
.notice p {
  margin: 2px 0 0 0;
  font-size: 13px;
}
.missing {
  color: #894707;
}
.footnote {
  padding: 15px var(--pad);
  margin: 0;
  font-size: 13px;
}
</style>
