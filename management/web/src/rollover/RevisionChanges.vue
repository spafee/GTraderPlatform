<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { decimalLabel, statementGroups, type DailyStatement } from './ledger'
import { changeLabel, changes, labels, type RevisionRow } from './revision'
const props = defineProps<{ rows: RevisionRow[] }>()
const last = computed(() => props.rows.at(-1)!)
const selected = shallowRef(props.rows[0].day)
const row = computed(() => props.rows.find((r) => r.day === selected.value) ?? props.rows[0])
const page = shallowRef(1)
const showAll = shallowRef(false)
const fields = computed(() =>
  statementGroups
    .flatMap((group) =>
      Object.entries(group.fields).map(([key, title]) => ({ key: key as keyof DailyStatement, title })),
    )
    .filter(({ key }) => showAll.value || /[1-9]/.test(row.value.delta[key])),
)
</script>
<template>
  <section class="changes" aria-label="追溯重算差异">
    <h3>
      末日影响 · {{ last.day }} <span>{{ last.before.currency }}</span>
    </h3>
    <dl>
      <div v-if="last.delta.closingLots !== '0' && /[1-9]/.test(last.delta.closingLots)">
        <dt>结存变化（手）</dt>
        <dd>{{ changeLabel(last.delta.closingLots) }}</dd>
      </div>
      <div v-for="key in changes" :key="key">
        <dt>{{ labels[key] }}变化</dt>
        <dd>{{ changeLabel(last.delta[key]) }}</dd>
      </div>
    </dl>
    <p class="muted">仅列末日结算差额。上场时保留后续成交与在途委托。</p>
    <div v-if="rows.length > 1" class="scroll" tabindex="0">
      <table aria-label="逐日重算">
        <thead>
          <tr>
            <th>结算日</th>
            <th>版本</th>
            <th class="numeric">结存差额（手）</th>
            <th class="numeric">手续费差额</th>
            <th v-for="key in changes" :key="key" class="numeric">{{ labels[key] }}差额</th>
          </tr>
        </thead>
        <tbody>
          <tr
            v-for="item in rows.slice((page - 1) * 6, page * 6)"
            :key="item.day"
            :class="{ chosen: item.day === row.day }"
          >
            <td>
              <button
                type="button"
                class="link"
                :aria-pressed="item.day === row.day"
                @click="selected = item.day"
              >
                {{ item.day }}
              </button>
            </td>
            <td>V{{ item.before.version }} → V{{ item.after.version }}</td>
            <td class="numeric">{{ changeLabel(item.delta.closingLots) }}</td>
            <td class="numeric">{{ changeLabel(item.delta.fee) }}</td>
            <td v-for="key in changes" :key="key" class="numeric">{{ changeLabel(item.delta[key]) }}</td>
          </tr>
        </tbody>
      </table>
    </div>
    <el-pagination
      v-if="rows.length > 6"
      v-model:current-page="page"
      :total="rows.length"
      :page-size="6"
      layout="prev,pager,next"
      size="small"
      :pager-count="5"
      @current-change="selected = rows[($event - 1) * 6].day"
    />
    <div class="toolbar">
      <h3>{{ row.day }} · V{{ row.before.version }} → V{{ row.after.version }}</h3>
      <label><input type="checkbox" v-model="showAll" />显示全部字段</label>
    </div>
    <p>
      结算价　{{ decimalLabel(row.before.mark) }} → {{ decimalLabel(row.after.mark) }}　结存
      {{ decimalLabel(row.before.statement.closingLots) }} →
      {{ decimalLabel(row.after.statement.closingLots) }} 手
    </p>
    <p
      v-if="
        (row.before.adjustment && row.before.adjustment !== '0') ||
        (row.after.adjustment && row.after.adjustment !== '0')
      "
    >
      当日累计调仓　{{ changeLabel(row.before.adjustment || '0') }} →
      {{ changeLabel(row.after.adjustment || '0') }} 手
    </p>
    <p>费率版本　{{ row.before.rateVersion }} → {{ row.after.rateVersion }}</p>
    <div v-if="fields.length" class="scroll" tabindex="0">
      <table aria-label="结算单字段差异">
        <thead>
          <tr>
            <th>项目</th>
            <th class="numeric">原结算</th>
            <th class="numeric">重算结果</th>
            <th class="numeric">差额</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="{ key, title } in fields" :key="key">
            <td>{{ title }}</td>
            <td class="numeric">{{ decimalLabel(row.before.statement[key]) }}</td>
            <td class="numeric code">{{ decimalLabel(row.after.statement[key]) }}</td>
            <td class="numeric">{{ changeLabel(row.delta[key]) }}</td>
          </tr>
        </tbody>
      </table>
    </div>
    <p v-else class="muted">本日结算单金额和手数未变化。</p>
  </section>
</template>
<style scoped>
@import '../operations/table.css';
.changes {
  display: grid;
  gap: 8px;
  min-width: 0;
}
h3 {
  color: var(--ink);
  font-size: 14px;
  margin: 0;
}
h3 span {
  font-weight: 400;
  color: var(--muted);
  font-size: 12px;
}
dl {
  display: grid;
  grid-auto-flow: column;
  grid-auto-columns: minmax(0, 1fr);
  background: var(--soft);
  gap: 10px;
  margin: 0;
  padding: 10px 12px;
  border-radius: 8px;
}
dt {
  color: var(--muted);
  font-size: 12px;
}
dd {
  margin: 4px 0 0;
  font-weight: 600;
  color: var(--ink);
  font-variant-numeric: tabular-nums;
  font-size: 16px;
}
.toolbar {
  justify-content: space-between;
  margin-top: 6px;
}
label {
  display: flex;
  align-items: center;
  gap: 4px;
  cursor: pointer;
}
.scroll :is(td, th) {
  padding: 0 10px;
  height: 32px;
}
.scroll :is(td, th):first-child {
  position: sticky;
  left: 0;
  background: var(--paper);
  box-shadow: 1px 0 var(--line);
}
.scroll th:first-child {
  background: var(--soft);
}
.scroll .chosen td {
  background: var(--hi);
}
@media (max-width: 520px) {
  dl {
    grid-auto-flow: row;
    gap: 6px;
  }
  dl div {
    display: flex;
    justify-content: space-between;
    align-items: baseline;
    gap: 8px;
  }
  dd {
    margin: 0;
    font-size: 14px;
  }
  .scroll :is(td, th) {
    padding-inline: 6px;
  }
}
</style>
