<script setup lang="ts">
import { useSession } from './session'
const session = useSession()
</script>
<template>
  <div class="source-note" role="note">
    {{
      session.user?.dataProfile === 'runtime'
        ? '离线交易进程 · 按运行批次核账 · 未连接实盘'
        : '演示环境 · 含预置样例，独立运行记录另标来源 · 未连接实盘'
    }}
  </div>
</template>
<style scoped>
.source-note {
  background: #e4efff;
  color: #21497e;
  text-align: center;
  font-size: 13px;
  padding: 6px 10px;
}
</style>
