<script setup lang="ts">
import { computed, ref, shallowRef } from 'vue'
import { ElMessage } from 'element-plus'
import { api, ApiError, errorText } from '../api'
import { useSession } from '../session'
import { amounts, labels, types, levels, choices, copy, title, type Rule } from './model'
import RuleSummary from './RuleSummary.vue'
const props = defineProps<{ rules: Rule[] }>()
const emit = defineEmits<{ done: [boolean] }>()
const session = useSession()
const rules = ref(props.rules.map(copy))
const index = shallowRef(0)
const r = computed(() => rules.value[index.value])
const fixed = computed(() => r.value.version > 0)
const busy = shallowRef(false),
  blocked = shallowRef(false),
  preview = shallowRef(false)
const reason = shallowRef(''),
  error = shallowRef('')
const scopes = computed(() =>
  Object.entries(levels).filter(
    ([key]) =>
      session.user?.allAccounts || key === 'account' || (key === 'group' && session.user?.groups.length),
  ),
)
const placeholders = {
  system: '',
  exchange: '交易所代码',
  product: '品种代码',
  contract: '合约代码',
  group: '账户组全名',
  account: '完整账户编号',
}
function reset() {
  const d = r.value
  if (d.kind === 'margin') {
    d.action = 'any'
    d.minimum = '0'
    d.tiers = []
  }
  if (d.kind === 'fee') {
    d.mode = 'single'
  }
  if (d.kind === 'margin' || d.scope === 'exchange') {
    d.discount = d.rebate = '0'
  }
  if (d.mode !== 'spread') d.pair = ''
  if (d.scope === 'system') d.target = ''
}
function duplicate() {
  const c = copy(r.value)
  c.version = 0
  rules.value.push(c)
  index.value = rules.value.length - 1
}
function remove() {
  rules.value.splice(index.value, 1)
  index.value = Math.min(index.value, rules.value.length - 1)
}
function check() {
  error.value = ''
  if (!reason.value.trim()) {
    error.value = '请填写申请原因'
    return
  }
  for (const [i, d] of rules.value.entries()) {
    if (
      !d.start ||
      (d.end && d.end < d.start) ||
      !d.currency ||
      (d.scope !== 'system' && !d.target.trim()) ||
      (d.mode === 'spread' && (!d.pair || !d.instrument))
    ) {
      index.value = i
      error.value = '请核对第 ' + (i + 1) + ' 项的作用对象、合约与生效日期'
      return
    }
    if (d.kind === 'margin' && /^0(?:\.0+)?$/.test(d.percent) && /^0(?:\.0+)?$/.test(d.fixed)) {
      index.value = i
      error.value = '保证金比例和固定金额不可同时为零'
      return
    }
  }
  preview.value = true
}
async function submit() {
  if (busy.value || blocked.value || !preview.value) return
  busy.value = true
  error.value = ''
  try {
    const res = await api<{ id: string }>('/api/rates', {
      method: 'POST',
      body: JSON.stringify({ reason: reason.value.trim(), rules: rules.value }),
    })
    ElMessage.success('申请 #' + res.id + ' 已提交，等待独立复核')
    emit('done', true)
  } catch (e) {
    error.value = errorText(e)
    blocked.value = !(e instanceof ApiError && e.status === 400)
    if (!blocked.value) preview.value = false
  } finally {
    busy.value = false
  }
}
function changeScope() {
  r.value.target = ''
  reset()
}
</script>
<template>
  <el-dialog
    :model-value="true"
    :title="preview ? '核对费率申请' : '编辑费率申请'"
    width="min(800px,94vw)"
    :close-on-click-modal="false"
    :close-on-press-escape="!busy"
    :show-close="!busy"
    @close="emit('done', false)"
  >
    <div class="rate-ui">
      <template v-if="preview">
        <p class="muted">共 {{ rules.length }} 项，整批提交。独立复核通过前不参与计算。</p>
        <template v-for="(d, i) in rules" :key="i">
          <strong
            >第 {{ i + 1 }} 项 ·
            {{ d.version ? 'v' + d.version + ' → v' + (d.version + 1) : '新增' }}</strong
          >
          <template v-if="d.version && props.rules[i]"
            ><p>调整前</p>
            <RuleSummary :rule="props.rules[i]" />
            <p>调整后</p></template
          >
          <RuleSummary :rule="d" />
        </template>
        <p>申请原因　{{ reason }}</p>
      </template>
      <form v-else id="rate-edit" @submit.prevent="check">
        <div class="rbar items">
          <select v-model="index" aria-label="批量规则">
            <option v-for="(d, i) in rules" :key="i" :value="i">
              {{ i + 1 }} / {{ rules.length }}　{{ title(d) }}
            </option>
          </select>
          <button class="link" type="button" :disabled="rules.length >= 50" @click="duplicate">
            复制为新项
          </button>
          <button v-if="rules.length > 1 && !fixed" class="link" type="button" @click="remove">
            移除此项
          </button>
        </div>
        <div class="rgrid">
          <label
            >类别<select v-model="r.kind" :disabled="fixed" @change="reset">
              <option v-for="(v, k) in types" :key="k" :value="k">{{ v }}</option>
            </select></label
          >
          <label
            >层级<select v-model="r.scope" :disabled="fixed" @change="changeScope">
              <option v-for="[k, v] in scopes" :key="k" :value="k">{{ v }}</option>
            </select></label
          >
          <label
            >作用对象<input
              v-model.trim="r.target"
              :disabled="fixed || r.scope === 'system'"
              :placeholder="placeholders[r.scope]"
              maxlength="40"
              required
          /></label>
          <label
            >币种<input
              v-model.trim="r.currency"
              :disabled="fixed"
              maxlength="3"
              required
              @change="r.currency = r.currency.toUpperCase()"
          /></label>
          <label>生效日期<input v-model="r.start" type="date" :disabled="fixed" required /></label>
          <label>截止日期（含当日）<input v-model="r.end" type="date" :min="r.start" /></label>
          <template v-for="(label, k) in labels" :key="k">
            <label
              v-if="!((k === 'action' && r.kind === 'margin') || (k === 'mode' && r.kind === 'fee'))"
              >{{ label }}
              <select v-model="r[k]" :disabled="fixed" @change="reset">
                <option v-if="k !== 'mode'" value="any">不限</option>
                <option v-for="(v, id) in choices[k]" :key="id" :value="id">{{ v }}</option>
              </select>
            </label>
          </template>
          <label
            >限定合约<input
              v-model.trim="r.instrument"
              :placeholder="r.mode === 'spread' ? '主合约' : '留空不限'"
              :required="r.mode === 'spread'"
              :disabled="fixed"
              maxlength="24"
          /></label>
          <label v-if="r.mode === 'spread'"
            >配对合约<input v-model.trim="r.pair" required :disabled="fixed" maxlength="24"
          /></label>
          <template v-for="(label, k) in amounts" :key="k">
            <label
              v-if="
                k === 'percent' ||
                k === 'fixed' ||
                (r.kind === 'fee' && (k === 'minimum' || r.scope !== 'exchange'))
              "
              >{{ k === 'fixed' && r.mode === 'spread' ? '每组固定金额' : label }}
              <input v-model.trim="r[k]" inputmode="decimal" maxlength="20" required />
            </label>
          </template>
        </div>
        <template v-if="r.kind === 'fee'">
          <div class="rbar tiers">
            <button
              type="button"
              class="link"
              :disabled="r.tiers.length >= 12"
              @click="
                r.tiers.push({
                  lots: (r.tiers.at(-1)?.lots ?? 1) + 1,
                  percent: r.percent,
                  fixed: r.fixed,
                })
              "
            >
              添加阶梯</button
            ><span class="muted">按本笔总手数选最高达标档，整笔采用该档。</span>
          </div>
          <div v-for="(tier, i) in r.tiers" :key="i" class="tier">
            <label
              >起始手数<input v-model.number="tier.lots" type="number" min="2" max="999999999" required
            /></label>
            <label>比例 (%)<input v-model.trim="tier.percent" inputmode="decimal" required /></label>
            <label>每手金额<input v-model.trim="tier.fixed" inputmode="decimal" required /></label>
            <button type="button" class="link" @click="r.tiers.splice(i, 1)">删除</button>
          </div>
        </template>
        <p class="muted">
          {{
            r.scope === 'exchange'
              ? '交易所标准独立生效，账户或公司规则不能降低底线。'
              : r.kind === 'margin'
                ? '公司保证金与交易所底线取较大值。'
                : '公司加收先按最低费保底，再依次减免和返还。'
          }}
          截止日期留空表示长期。
        </p>
        <label class="reason">申请原因<input v-model="reason" maxlength="200" required /></label>
      </form>
      <p v-if="error" role="alert" class="negative">{{ error }}</p>
      <div class="rbar end">
        <el-button :disabled="busy" @click="emit('done', false)">{{
          blocked ? '关闭并刷新' : '取消'
        }}</el-button>
        <el-button v-if="preview && !blocked" :disabled="busy" @click="preview = false"
          >返回修改</el-button
        >
        <el-button v-if="!preview" form="rate-edit" native-type="submit" type="primary"
          >核对申请</el-button
        >
        <el-button v-else-if="!blocked" type="primary" :loading="busy" @click="submit"
          >提交复核</el-button
        >
      </div>
    </div>
  </el-dialog>
</template>
<style scoped>
.items {
  margin-bottom: 16px;
}
.items select {
  flex: 1;
}
.tier {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr)) auto;
  align-items: end;
  margin: 8px 0;
  gap: 8px;
}
.tiers {
  margin-top: 10px;
}
</style>
