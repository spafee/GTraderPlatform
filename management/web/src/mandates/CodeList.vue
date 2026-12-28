<script setup lang="ts">
import { computed, ref } from 'vue'
import { useRead } from '../useRead'
import { useSession } from '../session'
import type { Page } from '../operations/schema'
import { lookupLabel } from '../operations/schema'
import { splitCodes } from './model'
const props = defineProps<{ label: string; kind: 'exchange' | 'product' | 'contract' }>()
const codes = defineModel<string[]>({ required: true })
const term = ref('')
const session = useSession()
const { data } = useRead<Page>(
  computed(() =>
    session.can('reference.read')
      ? '/api/ops/' + props.kind + '?q=' + encodeURIComponent(term.value.trim())
      : '',
  ),
)
function choose(values: string[]) {
  const list = splitCodes(values.join(','))
  codes.value = list.at(-1) === '*' ? ['*'] : list.filter((s) => s !== '*')
}
</script>
<template>
  <el-select
    :model-value="codes"
    :aria-label="label"
    remote
    multiple
    filterable
    allow-create
    default-first-option
    clearable
    :reserve-keyword="false"
    :remote-method="(q: string) => (term = q)"
    :placeholder="label + '代码，可多选'"
    @update:model-value="choose"
  >
    <el-option v-if="kind !== 'exchange'" label="授权范围内全部" value="*" />
    <el-option
      v-for="r in data?.items"
      :key="r.fields.code"
      :label="lookupLabel(r)"
      :value="r.fields.code"
    />
  </el-select>
</template>
