<script setup lang="ts">
import { computed, ref } from 'vue'
import { timestamp } from '../format'
import type { RiskCase } from './model'
type Receipt = NonNullable<RiskCase['desk']>[number]
const props = defineProps<{ rows: Receipt[] }>()
const scope = ref('全部')
const search = ref('')
const rules = { blocked: '本条拦截', checked: '本条未拦截', restored: '已核验解除' }
const outcomes = { rejected: '委托被拒', admitted: '委托已受理', observed: '策略未触发' }
function status(r: Receipt) {
  if (!r.at) return r.releasedBy ? '解除前无回执' : '待核验'
  return r.outcome ? outcomes[r.outcome] : '结果未记录'
}
const choices = computed(() => ['全部', ...new Set(props.rows.map(status))])
const visible = computed(() =>
  props.rows.filter(
    (r) =>
      (scope.value === '全部' || status(r) === scope.value) && r.account.includes(search.value.trim()),
  ),
)
</script>
<template>
  <details class="spaced" open>
    <summary>模拟交易首次核验 · {{ rows.filter((r) => r.at).length }}/{{ rows.length }} 户</summary>
    <div class="strip pick">
      <select class="field" v-model="scope" aria-label="按首次委托结果筛选">
        <option v-for="key in choices" :key="key" :value="key">
          {{ key }} {{ key === '全部' ? rows.length : rows.filter((r) => status(r) === key).length }}
        </option>
      </select>
      <input
        class="field"
        v-model="search"
        maxlength="20"
        aria-label="筛选回执账户"
        placeholder="账户编号"
      />
    </div>
    <div class="receipts" v-if="visible.length">
      <table aria-label="逐户模拟核验">
        <thead>
          <tr>
            <th>账户</th>
            <th>本条规则</th>
            <th>首次委托结果</th>
            <th>回执时间（北京）</th>
          </tr>
        </thead>
        <tbody>
          <template v-for="r in visible" :key="r.account">
            <tr>
              <td>{{ r.account }}</td>
              <td>
                {{ r.result ? rules[r.result] : '—' }}
                <div v-if="r.releasedBy">已由 #{{ r.releasedBy }} 解除</div>
              </td>
              <td :class="{ negative: r.outcome === 'rejected', warn: !r.at && !r.releasedBy }">
                {{ status(r) }}
              </td>
              <td>{{ r.at ? timestamp(r.at) : '—' }}</td>
            </tr>
            <tr v-if="r.at">
              <td colspan="4" class="note">
                交易员 {{ r.trader }} · 请求 {{ r.request }} 第 {{ r.line }} 行<span v-if="r.reason">
                  · {{ r.reason }}</span
                >
              </td>
            </tr>
          </template>
        </tbody>
      </table>
    </div>
    <p v-else role="status">没有匹配的账户</p>
    <p class="footnote">
      本条规则与委托最终结果分别记录。解除一条限制后，其他规则仍可拦截。待核验表示尚未收到首次回执，可能尚无新委托或回执仍在写入。旧回执未记录的结果不作推断。
    </p>
  </details>
</template>
<style scoped>
.pick {
  margin: 10px 0;
  flex-wrap: wrap;
}
.receipts {
  max-height: 34vh;
  overflow: auto;
}
.receipts th {
  position: sticky;
  top: 0;
  z-index: 1;
}
.receipts td.note {
  white-space: normal;
  overflow-wrap: anywhere;
  font-size: 12px;
  color: var(--muted);
  background: var(--soft);
  padding: 5px 12px;
  height: auto;
}
</style>
