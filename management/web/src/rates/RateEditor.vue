<script setup lang="ts">
import { computed, ref, shallowRef } from 'vue'
import { ElMessage } from 'element-plus'
import { api, ApiError, errorText } from '../api'
import { useSession } from '../session'
import {
  amounts,
  labels,
  types,
  levels,
  choices,
  copy,
  title,
  defaultPricing,
  normalize,
  canDiscount,
  pricingModes,
  pricingNote,
  usesAmounts,
  tierPeriods,
  type Rule,
} from './model'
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
  counter: '柜台账户编号',
  group: '账户组全名',
  master: '主账户编号',
  account: '完整账户编号',
}
function resetPricing() {
  r.value.pricing = defaultPricing(r.value)
  normalize(r.value)
}
function amountLabel(k: keyof typeof amounts, d: Rule) {
  if (k === 'fixed' && d.mode === 'spread') return '每组固定金额'
  if (k === 'percent' && d.pricing === 'add' && d.kind === 'margin') return '加收百分点'
  return amounts[k]
}
function removeTier(i: number) {
  r.value.tiers.splice(i, 1)
  if (!r.value.tiers.length) r.value.tierBasis = 'fill'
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
    if (d.pricing === 'multiple' && !/^[1-9]\d{0,9}(?:\.\d{1,8})?$/.test(d.factor || '')) {
      index.value = i
      error.value = '倍数至少为 1，整数最多 10 位，小数最多 8 位'
      return
    }
    if (
      d.kind === 'margin' &&
      usesAmounts(d) &&
      /^0(?:\.0+)?$/.test(d.percent) &&
      /^0(?:\.0+)?$/.test(d.fixed)
    ) {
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
  resetPricing()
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
            >类别<select v-model="r.kind" :disabled="fixed" @change="resetPricing">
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
              <select v-model="r[k]" :disabled="fixed" @change="normalize(r)">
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
        </div>
        <div class="pricing rgrid">
          <label v-if="r.scope !== 'exchange'"
            >公司计价方式
            <select v-model="r.pricing" @change="normalize(r)">
              <option v-for="(name, k) in pricingModes[r.kind]" :key="k" :value="k">{{ name }}</option>
            </select>
          </label>
          <label v-if="r.pricing === 'multiple'"
            >交易所倍数
            <input
              v-model.trim="r.factor"
              inputmode="decimal"
              required
              maxlength="19"
              placeholder="不低于 1"
            />
          </label>
          <template v-for="(_, k) in amounts" :key="k">
            <label
              v-if="
                k === 'discount' || k === 'rebate'
                  ? canDiscount(r)
                  : usesAmounts(r) && (k !== 'minimum' || r.kind === 'fee')
              "
            >
              {{ amountLabel(k, r) }}
              <input v-model.trim="r[k]" inputmode="decimal" maxlength="20" required />
            </label>
          </template>
          <label v-if="r.tiers.length"
            >阶梯计量周期
            <select v-model="r.tierBasis">
              <option v-for="(name, k) in tierPeriods" :key="k" :value="k">{{ name }}</option>
            </select>
          </label>
        </div>
        <template v-if="r.kind === 'fee' && usesAmounts(r)">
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
            ><span class="muted"
              >{{
                r.tierBasis === 'day' || r.tierBasis === 'month'
                  ? '同账户同合约累计手数含本笔，不分方向和动作。'
                  : '按本笔手数选档。'
              }}整笔采用已达到的最高档。</span
            >
          </div>
          <div v-for="(tier, i) in r.tiers" :key="i" class="tier">
            <label
              >起始手数<input v-model.number="tier.lots" type="number" min="2" max="999999999" required
            /></label>
            <label>比例 (%)<input v-model.trim="tier.percent" inputmode="decimal" required /></label>
            <label>每手金额<input v-model.trim="tier.fixed" inputmode="decimal" required /></label>
            <button type="button" class="link" @click="removeTier(i)">删除</button>
          </div>
        </template>
        <p class="muted">
          {{ pricingNote(r) }}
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
.pricing {
  margin-top: 16px;
  padding-top: 14px;
  border-top: 1px solid var(--line);
}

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
