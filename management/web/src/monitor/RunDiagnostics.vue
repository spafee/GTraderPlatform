<script setup lang="ts">
import { ref } from 'vue'
import ObservedEvents from '../trading/ObservedEvents.vue'
import RunBusiness from '../RunBusiness.vue'
import RunRecords from '../RunRecords.vue'
import { pages } from '../navigation'
const views = pages.filter(
  (p) => !['home', 'accounts', 'funds', 'trading', 'monitor', 'audit', 'access'].includes(p.id),
)
const inspecting = ref(false)
const page = ref('')
</script>
<template>
  <section class="panel">
    <div class="toolbar">
      <strong>交易核账</strong>
      <select v-model="page" aria-label="核账分类">
        <option value="">原始记录与更正</option>
        <option v-for="p of views" :key="p.id" :value="p.id">{{ p.title }}</option>
      </select>
      <button @click="inspecting = true">持续交易观测</button>
    </div>
    <el-dialog
      v-if="inspecting"
      v-model="inspecting"
      title="持续交易观测"
      width="min(1140px,95vw)"
      top="5vh"
    >
      <ObservedEvents />
    </el-dialog>
    <RunBusiness v-if="page" :key="page" :page="page" />
    <RunRecords v-else page="monitor" />
  </section>
</template>
