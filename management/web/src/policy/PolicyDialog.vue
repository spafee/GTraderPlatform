<script setup lang="ts">
import { computed, reactive, shallowRef } from 'vue'
import { ElMessage } from 'element-plus'
import { api, ApiError, errorText } from '../api'
import { useSession } from '../session'
import { timestamp } from '../format'
import { domains, changes, effects, invalid, type Task, type Policy, type Version } from './model'

const { task, data } = defineProps<{ task: Task; data: Policy }>()
const emit = defineEmits<{ close: [saved: boolean] }>()
const session = useSession()
const item = task.kind === 'detail' ? task.item : undefined
const before = item?.before ?? data.current
const config = reactive({ ...(item?.config ?? (task.kind === 'rollback' ? task.config : data.current)) })
const local = data.domain === 'management'
const canReview = computed(
  () => item?.state === 'pending' && item.proposer !== session.user?.username && session.can('review'),
)
const title = item
  ? '参数版本 v' + item.version
  : task.kind === 'rollback'
    ? task.source
      ? '申请回退至 v' + task.source
      : '申请恢复程序默认值'
    : '新建版本'
const reason = shallowRef(''),
  issue = shallowRef(''),
  action = shallowRef('')
const busy = shallowRef(false),
  blocked = shallowRef(false)
const editing = computed(() => task.kind === 'publish' && !action.value)
const diff = computed(() => changes(data.fields, before, config))
const base = item?.previous ?? data.version
const milestone = computed(() =>
  action.value === 'rejected'
    ? '驳回该版本'
    : item
      ? local
        ? '通过后生效'
        : '通过离线版本'
      : '提交独立复核',
)
function check(value: string) {
  if (!reason.value) return
  issue.value = ''
  if (task.kind === 'publish') {
    const wrong = data.fields.find((f) => invalid(f, config[f.key]))
    if (wrong) {
      issue.value = '请核对' + wrong.label
      return
    }
    if (!diff.value.length && (base || local)) {
      issue.value = '请至少修改一项参数'
      return
    }
  }
  action.value = value
}
async function submit() {
  if (!action.value || busy.value || blocked.value) return
  busy.value = true
  try {
    const path = item ? '/' + item.id + '/review' : ''
    const body = item
      ? { version: item.version, decision: action.value }
      : {
          action: task.kind,
          previous: base,
          ...(task.kind === 'rollback' ? { source: task.source } : { config }),
        }
    const result = await api<{ effect?: Version['effect'] }>('/api/policy/versions' + path, {
      method: 'POST',
      body: JSON.stringify({ ...body, domain: data.domain, reason: reason.value }),
    })
    ElMessage.success(result.effect ? effects[result.effect] : '已提交复核')
    emit('close', true)
  } catch (e) {
    issue.value = errorText(e)
    blocked.value = !(e instanceof ApiError && e.status === 400)
    if (!blocked.value) action.value = ''
  } finally {
    busy.value = false
  }
}
</script>
<template>
  <el-dialog
    :model-value="true"
    width="min(700px,94vw)"
    :title="title"
    :show-close="!busy"
    :close-on-click-modal="false"
    :close-on-press-escape="!busy"
    @close="emit('close', false)"
  >
    <section class="dialog">
      <p>
        <strong>{{ domains[data.domain] }}</strong> · 基准
        {{ base ? 'v' + base : local ? '程序默认' : '初始模板' }} · {{ diff.length }} 项变更
      </p>
      <p class="hold">
        {{
          local
            ? '独立复核后应用于管理端监控。保留天数缩短将清除超过期限的采样及已结束告警。'
            : '仅生成离线版本，未接入交易系统。请勿填写密码、密钥或真实连接地址。'
        }}
      </p>
      <div v-if="editing" class="fields">
        <label v-for="f in data.fields" :key="f.key">
          <strong>{{ f.label }}</strong>
          <select v-if="f.options" v-model="config[f.key]" :aria-label="f.label">
            <option v-for="opt in f.options" :key="opt" :value="opt">{{ opt }}</option>
          </select>
          <input
            v-else
            v-model.trim="config[f.key]"
            :inputmode="f.max ? 'numeric' : 'text'"
            maxlength="24"
            :aria-label="f.label"
          />
          <small>{{
            f.options
              ? '原值 ' + before[f.key]
              : f.max
                ? f.min + '–' + f.max + ' ' + f.unit
                : '大写字母开头，可含数字、短横线和下划线'
          }}</small>
        </label>
      </div>
      <div v-else class="scroll">
        <table aria-label="参数差异">
          <thead>
            <tr>
              <th>参数</th>
              <th>基准值</th>
              <th>版本值</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="f in data.fields" :key="f.key">
              <td>{{ f.label }}</td>
              <td>{{ before[f.key] }} {{ f.unit }}</td>
              <td :class="{ changed: before[f.key] !== config[f.key] }">
                {{ config[f.key] }} {{ f.unit }}
              </td>
            </tr>
          </tbody>
        </table>
      </div>
      <template v-if="item">
        <p>
          {{ effects[item.effect] }} ·
          {{
            item.action === 'rollback'
              ? item.source
                ? '回退至 v' + item.source
                : '恢复默认'
              : '申请发布'
          }}
        </p>
        <p>申请人 {{ item.proposer }} · {{ timestamp(item.proposedAt) }}（北京）　{{ item.reason }}</p>
        <p v-if="item.reviewedAt">
          复核人 {{ item.reviewer }} · {{ timestamp(item.reviewedAt) }}（北京）　{{
            item.decisionReason
          }}
        </p>
        <p v-if="item.state === 'pending' && item.proposer === session.user?.username" class="hold">
          不能复核本人的申请。
        </p>
      </template>
      <template v-if="!item || canReview">
        <label v-if="!action"
          >{{ item ? '复核意见' : '申请原因' }}<input v-model.trim="reason" maxlength="200"
        /></label>
        <div v-else class="summary">
          <strong>{{ milestone }}</strong>　{{ reason }}
        </div>
      </template>
      <p class="hold" v-if="issue" role="alert">{{ issue }}</p>
      <div class="toolbar end">
        <el-button :disabled="busy" @click="emit('close', false)">关闭</el-button>
        <template v-if="!blocked">
          <template v-if="action">
            <el-button :disabled="busy" @click="action = ''">返回</el-button>
            <el-button type="primary" :loading="busy" @click="submit">确认提交</el-button>
          </template>
          <template v-else-if="canReview">
            <el-button :disabled="!reason" @click="check('rejected')">驳回</el-button>
            <el-button type="primary" :disabled="!reason" @click="check('approved')">{{
              local ? '通过并生效' : '复核通过'
            }}</el-button>
          </template>
          <el-button v-else-if="!item" type="primary" :disabled="!reason" @click="check('submit')"
            >核对申请</el-button
          >
        </template>
      </div>
    </section>
  </el-dialog>
</template>
<style scoped>
@import '../operations/table.css';
.dialog {
  font-size: 13px;
  line-height: 1.65;
  display: grid;
  gap: 12px;
  grid-template-columns: minmax(0, 1fr);
  overflow-wrap: anywhere;
}
.fields {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(min(230px, 100%), 1fr));
  gap: 12px;
}
.dialog label {
  display: grid;
  gap: 4px;
  min-width: 0;
}
.dialog input,
.dialog select {
  width: 100%;
  min-width: 0;
  height: 34px;
  border: 1px solid #d9e1ec;
  border-radius: 7px;
  padding: 0 9px;
  background: var(--paper);
  color: var(--ink);
}
small {
  color: var(--muted);
  font-size: 12px;
}
.changed {
  font-weight: 600;
  color: var(--accent);
}
.hold {
  color: #925114;
}
.summary {
  padding: 10px 12px;
  background: var(--hi);
  border-radius: 8px;
}
</style>
