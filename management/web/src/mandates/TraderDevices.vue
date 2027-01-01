<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { api, errorText } from '../api'
import { useRead } from '../useRead'
import { useSession } from '../session'
import type { Profile } from '../accounts/directory'

const props = defineProps<{ account: string }>()
defineEmits<{ close: [] }>()
function utc(value?: string | null) {
  return value ? new Date(value).toISOString().slice(0, 16) : ''
}
type Policy = {
  window: { preferred: string; from: string | null; until: string | null }
  version: number
  restricted: boolean
  addresses: string[]
  keys: string[]
  applicant: string
  reason: string
}
type View = { trader: string; current: Policy; pending: Policy | null }
const session = useSession()
const { data: profile } = useRead<Profile>(
  computed(() =>
    props.account ? '/api/accounts/' + encodeURIComponent(props.account) + '/profile' : '',
  ),
)
const entry = ref('')
const trader = ref('')
const reason = ref('')
const preferred = ref('')
const from = ref('')
const until = ref('')
const restricted = ref(true)
const addresses = ref('')
const keys = ref('')
const busy = ref(false)
const failure = ref('')
const message = ref('')
const uncertain = ref(false)
const { data, error, refresh } = useRead<View>(
  computed(() =>
    trader.value ? '/api/mandates/devices?trader=' + encodeURIComponent(trader.value) : '',
  ),
)
const active = computed(() => (data.value?.trader === entry.value ? data.value : undefined))
const canReview = computed(
  () => session.can('review') && active.value?.pending?.applicant !== session.user?.username,
)
watch(entry, () => {
  trader.value = ''
  failure.value = ''
  message.value = ''
})
watch(data, (v) => {
  const policy = v?.pending ?? v?.current
  preferred.value = policy?.window.preferred ?? ''
  from.value = utc(policy?.window.from)
  until.value = utc(policy?.window.until)
  restricted.value = policy?.restricted ?? true
  addresses.value = policy?.addresses.join('\n') ?? ''
  keys.value = policy?.keys.join('\n') ?? ''
  reason.value = ''
})
function lookup() {
  failure.value = ''
  message.value = ''
  uncertain.value = false
  if (trader.value === entry.value) refresh()
  else trader.value = entry.value
}
function lines(s: string) {
  return s
    .trim()
    .split(/[\s,，]+/)
    .filter(Boolean)
}
async function submit(decision?: 'approved' | 'rejected') {
  const view = active.value
  if (
    !view ||
    busy.value ||
    uncertain.value ||
    !reason.value ||
    Boolean(decision) !== Boolean(view.pending)
  )
    return
  failure.value = ''
  message.value = ''
  busy.value = true
  try {
    data.value = await api<View>('/api/mandates/devices', {
      method: 'POST',
      body: JSON.stringify({
        trader: view.trader,
        version: (view.pending ?? view.current).version,
        reason: reason.value,
        ...(decision
          ? { decision }
          : {
              window: {
                preferred: preferred.value,
                from: from.value ? from.value + ':00Z' : null,
                until: until.value ? until.value + ':00Z' : null,
              },
              restricted: restricted.value,
              addresses: lines(addresses.value),
              keys: lines(keys.value),
            }),
      }),
    })
    message.value =
      decision === 'approved'
        ? '已生效，旧交易会话已失效'
        : decision === 'rejected'
          ? '已驳回，原配置继续生效'
          : '已提交，等待另一位有权限的操作员复核'
  } catch (e) {
    failure.value = errorText(e)
    uncertain.value = true
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    title="交易员登录限制"
    width="min(660px,96vw)"
    :show-close="!busy"
    :close-on-click-modal="false"
    :close-on-press-escape="!busy"
    @close="$emit('close')"
  >
    <form class="lookup" @submit.prevent="lookup">
      <label
        >交易员编号<input
          required
          v-model.trim="entry"
          maxlength="32"
          list="devices-traders"
          :disabled="busy"
          placeholder="选择或输入编号"
      /></label>
      <datalist id="devices-traders">
        <option v-for="t in profile?.bindings.traders" :key="t" :value="t" />
      </datalist>
      <el-button native-type="submit" :disabled="!entry || busy">查询配置</el-button>
    </form>
    <p class="muted">按交易员设置，对名下所有子账户生效。新交易员默认限制 MAC 地址。</p>
    <p v-if="error || failure" class="negative" role="alert">{{ error || failure }}</p>
    <p v-if="message" role="status">{{ message }}</p>
    <section v-if="active">
      <strong
        >{{ active.trader }} · 当前{{
          active.current.restricted ? '限制 MAC 地址' : '不限制 MAC 地址'
        }}
        · {{ active.current.version ? '版本 ' + active.current.version : '系统默认' }}</strong
      >
      <p>当前默认子账户　{{ active.current.window.preferred || '未指定' }}</p>
      <p>
        授权时间（UTC）　{{ utc(active.current.window.from).replace('T', ' ') || '不设起点' }} 至
        {{ utc(active.current.window.until).replace('T', ' ') || '不设截止' }}
      </p>
      <p>允许地址　{{ active.current.addresses.join('、') || '未登记' }}</p>
      <details v-if="active.current.keys.length">
        <summary>当前客户端公钥（{{ active.current.keys.length }}）</summary>
        <code v-for="k in active.current.keys" :key="k">{{ k }}</code>
      </details>
      <p v-if="active.pending">待复核 · {{ active.pending.applicant }} · {{ active.pending.reason }}</p>
      <fieldset :disabled="busy || uncertain || !!active.pending || !session.admin">
        <legend>{{ active.pending ? '待生效配置' : '申请变更' }}</legend>
        <label
          >默认子账户<input v-model.trim="preferred" placeholder="可留空，须已绑定且状态正常"
        /></label>
        <div class="times">
          <label>生效时间（UTC）<input type="datetime-local" v-model="from" /></label>
          <label>截止时间（UTC）<input type="datetime-local" v-model="until" /></label>
        </div>
        <small>留空表示不设该边界。到达截止时间后，已登录的会话也会失效。</small>
        <label class="toggle"><input type="checkbox" v-model="restricted" />限制 MAC 地址</label>
        <label
          >允许的 MAC 地址（每行一个）<textarea
            v-model.trim="addresses"
            rows="3"
            placeholder="02:12:34:56:78:AB"
          />
        </label>
        <label
          >客户端公钥（每行一个）<textarea
            v-model.trim="keys"
            rows="2"
            placeholder="粘贴交易客户端登记时显示的公钥，请勿填写私钥"
          />
        </label>
      </fieldset>
      <p class="negative" v-if="!lines(keys).length || (restricted && !lines(addresses).length)">
        未登记公钥或限制名单为空时，该交易员无法登录。
      </p>
      <p v-else-if="!restricted" class="negative">
        关闭限制后，持有已登记身份的客户端可从任意网卡登录。
      </p>
      <template v-if="active.pending ? canReview : session.admin">
        <label
          >{{ active.pending ? '复核意见' : '变更原因'
          }}<input maxlength="200" v-model.trim="reason" :disabled="busy || uncertain"
        /></label>
        <div class="actions">
          <el-button
            v-if="active.pending"
            :disabled="!reason || busy || uncertain"
            @click="submit('rejected')"
            >驳回</el-button
          >
          <el-button
            type="primary"
            :disabled="!reason || busy || uncertain"
            @click="submit(active.pending ? 'approved' : undefined)"
            >{{ active.pending ? '批准并生效' : '提交复核' }}</el-button
          >
        </div>
      </template>
    </section>
  </el-dialog>
</template>
<style scoped>
.times {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(min(210px, 100%), 1fr));
  gap: 10px;
}

.lookup,
.toggle,
.actions {
  display: flex;
  gap: 10px;
  align-items: center;
  flex-wrap: wrap;
}
.lookup {
  align-items: flex-end;
}
.lookup label {
  flex: 1;
}
label:not(.toggle),
fieldset,
section {
  display: grid;
  gap: 8px;
  min-width: 0;
}
fieldset {
  margin: 4px 0;
  padding: 14px;
  border: 1px solid var(--line, #dbe3ef);
  border-radius: 6px;
}
textarea,
code {
  font: 13px/1.6 monospace;
  overflow-wrap: anywhere;
  display: block;
}
input:not([type='checkbox']),
textarea {
  border: 1px solid var(--line, #dbe3ef);
  border-radius: 4px;
  min-width: 0;
  padding: 6px 9px;
  color: inherit;
  background: transparent;
}
.actions {
  justify-content: flex-end;
  margin-top: 8px;
}
p {
  margin: 6px 0;
  overflow-wrap: anywhere;
}
</style>
