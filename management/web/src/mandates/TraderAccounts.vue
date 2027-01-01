<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { useRead } from '../useRead'

const props = defineProps<{ trader: string; day: string; account: string }>()
defineEmits<{ select: [id: string] }>()
type Item = { id: string; name: string; master: string; authorization: string; status: string }
const after = ref('')
const query = ref('')
watch(
  () => [props.trader, props.day],
  () => {
    query.value = ''
    after.value = ''
  },
)
const { data, error, refresh } = useRead<{ accounts: Item[]; next: string }>(
  computed(() =>
    query.value
      ? '/api/mandates/trader-accounts?' +
        new URLSearchParams({ trader: query.value, day: props.day, after: after.value })
      : '',
  ),
)
function lookup() {
  if (query.value === props.trader && !after.value) refresh()
  after.value = ''
  query.value = props.trader
}
</script>
<template>
  <el-button link type="primary" :disabled="!trader" @click="lookup">查看该交易员的账户</el-button>
  <p v-if="error" class="negative">{{ error }}</p>
  <section v-if="data" aria-label="交易员绑定账户">
    <p v-if="!data.accounts.length">未找到该交易员绑定的账户</p>
    <button
      v-for="item in data.accounts"
      :key="item.id"
      type="button"
      :aria-pressed="account === item.id"
      @click="$emit('select', item.id)"
    >
      <strong>{{ item.id }}　{{ item.name }}</strong
      ><span>主户 {{ item.master }} · {{ item.status }}</span
      ><span>{{ item.authorization }}</span>
    </button>
    <el-button v-if="after" link @click="after = ''">返回首页</el-button>
    <el-button v-if="data.next" link @click="after = data.next">下一页</el-button>
  </section>
</template>
<style scoped>
section {
  max-height: 180px;
  overflow: auto;
  margin: 8px 0;
}
button[aria-pressed] {
  display: grid;
  width: 100%;
  grid-template-columns: repeat(auto-fit, minmax(min(200px, 100%), 1fr));
  gap: 6px;
  padding: 8px;
  border: 0;
  border-bottom: 1px solid var(--line);
  background: white;
  text-align: left;
  color: var(--text);
  cursor: pointer;
}
button[aria-pressed='true'],
button[aria-pressed]:hover {
  background: var(--soft);
  color: var(--ink);
}
</style>
