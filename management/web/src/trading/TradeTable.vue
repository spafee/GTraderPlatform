<script setup lang="ts">
import { computed, shallowRef, watch } from 'vue'
import {
  display,
  heading,
  fields,
  numeric,
  tabs,
  tone,
  sources,
  trace,
  type View,
  type Row,
  type Page,
  type Source,
} from './model'
const props = defineProps<{ view: View; data?: Page }>()
const run = computed(() => props.view.filters.source === 'run')
const emit = defineEmits<{ trace: [next: View] }>()
const selected = shallowRef<Row>()
watch(
  () => props.view,
  () => (selected.value = undefined),
)
function related(row: Row) {
  const next = trace(props.view, row)
  if (next) emit('trace', next)
}
</script>
<template>
  <div class="scroll">
    <table :aria-label="tabs[view.kind]">
      <thead>
        <tr>
          <th>操作</th>
          <th v-for="key in fields(view.kind, run)" :key="key" :class="{ numeric: numeric(key) }">
            {{ heading(view.kind, key, run) }}
          </th>
          <th>截止序号</th>
        </tr>
      </thead>
      <tbody>
        <tr
          v-for="(row, index) in data?.items"
          :key="[row.account, row.orderId, row.fillId, row.status, index].join('|')"
        >
          <td>
            <button type="button" class="link" @click="selected = row">详情</button>
            <button
              type="button"
              class="link"
              v-if="view.kind !== 'events' && trace(view, row)"
              @click="related(row)"
            >
              {{ view.kind === 'positions' ? '逐笔' : '追踪' }}
            </button>
          </td>
          <td
            v-for="key in fields(view.kind, run)"
            :key="key"
            :class="[
              { numeric: numeric(key), code: key === 'account', reason: key === 'reason' },
              key === 'status' ? tone(row.status) : '',
            ]"
          >
            <span v-if="key === 'reason'" :title="row.reason">{{
              display(view.kind, row, key, run)
            }}</span>
            <template v-else>{{ display(view.kind, row, key, run) }}</template>
          </td>
          <td class="muted">{{ row.cutoff || '不可用' }}</td>
        </tr>
      </tbody>
    </table>
  </div>
  <el-dialog
    v-if="selected"
    :model-value="true"
    append-to-body
    :title="tabs[view.kind] + '详情'"
    width="min(480px,94vw)"
    @close="selected = undefined"
  >
    <div class="muted">
      {{ sources[view.filters.source as Source] }} · {{ view.filters.day }} · 截止序号
      {{ selected.cutoff || '不可用' }}
    </div>
    <p v-if="!data?.items.includes(selected)" class="warn">
      页面已刷新，此处仍显示打开时的快照。请关闭后重新查看。
    </p>
    <section v-if="run && ['fills', 'changes'].includes(view.kind)" aria-label="成交修订记录">
      <h4>成交修订记录 · 交易代 {{ selected.generation || '—' }}</h4>
      <p v-if="selected.trailGap || !selected.trail?.length" class="warn">
        观测记录不完整，仅显示核账结果。
      </p>
      <ol v-else class="trail">
        <li v-for="step in selected.trail" :key="step.sequence">
          <strong>{{
            step.kind === 'fill' ? '原始成交' : step.kind === 'reverse' ? '冲销' : '替换'
          }}</strong>
          <span v-if="step.kind !== 'fill'">
            · 版本 {{ step.prior }} → {{ step.revision }} · 更正编号 {{ step.correction }}</span
          >
          <div>
            {{
              step.kind === 'reverse'
                ? '有效数量 0 手，无有效价格'
                : step.quantity + ' 手 × ' + step.price + ' 跳'
            }}
          </div>
          <small class="muted"
            >观测序号 {{ step.sequence }} · 来源序号 {{ step.sourceSequence || '—'
            }}<template v-if="step.producer">
              · 生产者 {{ step.producer }} · 来源代 {{ step.epoch || '—' }}</template
            ></small
          >
        </li>
      </ol>
    </section>
    <dl>
      <template v-for="key in fields(view.kind, run)" :key="key">
        <dt>{{ heading(view.kind, key, run) }}</dt>
        <dd :class="key === 'status' ? tone(selected.status) : ''">
          {{ display(view.kind, selected, key, run) }}
        </dd>
      </template>
    </dl>
    <p class="warn" v-if="selected.status === 'extra'">
      {{ run ? '仅有观测记录，未核实对应交易。' : '仅有柜台记录，无法关联内部委托。' }}
    </p>
    <p class="warn" v-else-if="selected.status === 'pending' || selected.status === 'abnormal'">
      该笔状态未确认，请核对原始事件。交易查询不执行重发或撤单。
    </p>
    <template #footer>
      <el-button @click="selected = undefined">关闭</el-button>
      <el-button v-if="trace(view, selected)" type="primary" @click="related(selected)">{{
        view.kind === 'positions' ? '查看持仓明细' : '查看关联事件'
      }}</el-button>
    </template>
  </el-dialog>
</template>
<style scoped>
@import '../operations/table.css';
.scroll {
  max-height: min(65vh, 820px);
}
.scroll th {
  position: sticky;
  top: 0;
  z-index: 1;
}
.scroll .reason {
  max-width: 260px;
  overflow: hidden;
  text-overflow: ellipsis;
}
.link + .link {
  margin-left: 12px;
}
dl {
  display: grid;
  grid-template-columns: auto minmax(0, 1fr);
  gap: 10px 14px;
}
dt {
  color: var(--muted);
}
dd {
  text-align: right;
  margin: 0;
  font-variant-numeric: tabular-nums;
  overflow-wrap: anywhere;
}
</style>

<style scoped>
.trail {
  padding-left: 22px;
  max-height: 32vh;
  overflow: auto;
  overflow-wrap: anywhere;
}
.trail li {
  padding: 5px 0;
  line-height: 1.6;
}
</style>
