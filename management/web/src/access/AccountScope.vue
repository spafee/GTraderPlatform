<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import type { Portfolio } from '../types'
import { normalizeGroups, type Directory } from '../accounts/directory'
import { useRead } from '../useRead'

const all = defineModel<boolean>('all', { required: true })
const accountGroups = defineModel<string[]>('groups', { required: true })
const accounts = defineModel<string[]>('accounts', { required: true })
const query = shallowRef('')
const directory = useRead<Directory>(shallowRef('/api/account-directory'))
const choices = computed(() => normalizeGroups(directory.data.value))
const { data, error } = useRead<Portfolio>(
  computed(() =>
    all.value ? '' : '/api/accounts?size=20&days=0&q=' + encodeURIComponent(query.value.trim()),
  ),
)
</script>

<template>
  <fieldset>
    <legend>交易账户范围</legend>
    <label><input type="checkbox" v-model="all" />全部交易账户（含后续新增）</label>
    <template v-if="!all">
      <p class="muted">所选账户组与独立账户合并生效。组内后续新增的账户自动纳入范围。</p>
      <p v-if="directory.error.value" role="alert" class="negative">
        无法加载账户组。已选组保持不变。<button class="link" type="button" @click="directory.refresh">
          重试
        </button>
      </p>
      <p v-else-if="!directory.data.value" class="muted">正在读取账户组…</p>
      <div class="choices">
        <label v-for="group in choices" :key="group"
          ><input type="checkbox" v-model="accountGroups" :value="group" />{{ group }}</label
        >
      </div>
      <el-select
        id="access-accounts"
        aria-label="独立账户"
        v-model="accounts"
        multiple
        filterable
        remote
        :remote-method="(value: string) => (query = value)"
        :reserve-keyword="false"
        :loading="!data && !error"
        placeholder="输入账户号或名称，单独添加账户"
        no-data-text="未查到匹配的账户"
      >
        <el-option
          v-for="account in data?.items"
          :key="account.id"
          :value="account.id"
          :label="account.id + ' · ' + account.name"
        />
      </el-select>
      <p v-if="error" role="alert" class="negative">{{ error }}</p>
      <p v-else-if="data && data.total > data.items.length" class="muted">
        显示前 {{ data.items.length }} 项，可输入完整账户号查找。
      </p>
    </template>
  </fieldset>
</template>
<style scoped>
fieldset {
  padding: 8px 12px 12px;
  margin: 0;
  border: 1px solid var(--line);
  border-radius: 8px;
  min-width: 0;
}
label {
  display: inline-flex;
  align-items: center;
  min-height: 32px;
  gap: 4px;
  cursor: pointer;
}
input {
  accent-color: var(--accent);
}
.choices {
  display: flex;
  gap: 0 12px;
  flex-wrap: wrap;
  margin-bottom: 8px;
}
p {
  font-size: 12px;
  line-height: 1.6;
  margin: 5px 0;
}
</style>
