<script setup lang="ts">
import { timestamp } from '../format'
import { scopes, sources, type Snapshot } from './model'
defineProps<{ snapshot: Snapshot }>()
</script>
<template>
  <div class="box">
    <strong
      >{{ scopes[snapshot.scope] }} · {{ snapshot.target }}　{{ snapshot.day }}　{{
        sources[snapshot.source]
      }}　{{ snapshot.currency }}</strong
    >
    <p v-if="snapshot.fundGap" class="warn">{{ snapshot.fundGap }}</p>
    <p v-if="snapshot.tradeGap" class="warn">{{ snapshot.tradeGap }}</p>
    <p v-else-if="!snapshot.complete">交易投影为局部样本，不能据此确认账户全部风险。</p>
    <details v-if="snapshot.marks?.length">
      <summary>查看日内合成损益 · {{ snapshot.marks.length }} 个观测点</summary>
      <div class="scroll">
        <table aria-label="日内合成损益">
          <thead>
            <tr>
              <th>观测时刻（北京）</th>
              <th>累计交易损益 {{ snapshot.currency }}</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="mark in snapshot.marks" :key="mark.at">
              <td>{{ timestamp(mark.at) }}</td>
              <td>{{ mark.pnl }}</td>
            </tr>
          </tbody>
        </table>
      </div>
    </details>
    <details>
      <summary>查看 {{ snapshot.members.length }} 户数据来源和截止</summary>
      <div class="scroll">
        <table aria-label="观察依据">
          <thead>
            <tr>
              <th>账户</th>
              <th>交易截止（北京）</th>
              <th>序号</th>
              <th>账面更新（北京）</th>
              <th>账面版本</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="member in snapshot.members" :key="member.id">
              <td>{{ member.id }} · {{ member.name }}</td>
              <td>{{ member.asOf ? timestamp(member.asOf) : '—' }}</td>
              <td>{{ member.cutoff || '—' }}</td>
              <td>{{ member.bookTime ? timestamp(member.bookTime) : '—' }}</td>
              <td>{{ member.bookVersion ? 'v' + member.bookVersion : '—' }}</td>
            </tr>
          </tbody>
        </table>
      </div>
    </details>
  </div>
</template>
<style scoped>
.scroll {
  max-height: 180px;
}
</style>
