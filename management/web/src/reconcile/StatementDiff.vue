<script setup lang="ts">
import { computed } from 'vue'
import { classes, discrepancy, fields, type Snapshot } from './model'
import FxTable from './FxTable.vue'
const props = defineProps<{ snapshot: Snapshot }>()
const book = computed(() => props.snapshot.book)
const internal = computed(() => Object.fromEntries(book.value.items.map((r) => [r.currency, r])))
</script>
<template>
  <div class="block">
    <strong>{{ book.account }} · {{ book.name }} · {{ book.group }}</strong
    >　{{ book.counter }} / {{ book.external }}　{{
      snapshot.source === 'split'
        ? '柜台分账单 ' + book.statements?.join('、')
        : snapshot.source === 'csv'
          ? 'CSV 对账单'
          : '手工录入'
    }}
    <p>交易日 {{ book.day }}　截止 {{ book.cutoff }}　账户 v{{ book.version }}</p>
    <p :class="snapshot.issues ? 'warn' : 'positive'">
      {{ snapshot.items.length }} 个币种，{{ snapshot.issues }}
      个待核对。差额按内部减柜台计算，空缺以“—”表示。
    </p>
  </div>
  <div class="scroll report">
    <table class="figures" aria-label="对账差异">
      <thead>
        <tr>
          <th>币种 / 结论</th>
          <th>科目</th>
          <th>内部账面</th>
          <th>模拟柜台</th>
          <th>差额</th>
        </tr>
      </thead>
      <tbody v-for="line in snapshot.items" :key="line.currency">
        <tr v-for="(label, k, i) in fields" :key="k">
          <td v-if="!i" :rowspan="Object.keys(fields).length">
            <strong>{{ line.currency }}</strong>
            <small v-if="internal[line.currency]">v{{ internal[line.currency].version }}</small
            ><br /><span :class="line.class === 'matched' ? 'positive' : 'warn'">{{
              classes[line.class]
            }}</span>
          </td>
          <td>{{ label }}</td>
          <td>{{ internal[line.currency]?.fields[k] ?? '—' }}</td>
          <td>{{ line.external?.[k] ?? '—' }}</td>
          <td :class="{ negative: discrepancy(line.delta?.[k]) }">{{ line.delta?.[k] ?? '—' }}</td>
        </tr>
      </tbody>
    </table>
  </div>
  <details>
    <summary>查看截止时点的汇率和折算依据</summary>
    <FxTable :book="book" />
  </details>
</template>
<style scoped>
.report {
  max-height: 34dvh;
}
.report th {
  position: sticky;
  top: 0;
  z-index: 1;
}
.report th:first-child {
  z-index: 2;
}
.report :is(td, th) {
  height: 32px;
}
details {
  margin-top: 10px;
}
summary {
  cursor: pointer;
  color: var(--accent);
}
</style>
