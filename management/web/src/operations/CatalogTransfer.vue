<script setup lang="ts">
import { computed, onBeforeUnmount, shallowRef } from 'vue'
import { Download, Upload } from '@lucide/vue'
import { ElMessage } from 'element-plus'
import { api, request, errorText } from '../api'
import { catalogs, showField, type Kind, type RecordRow } from './schema'

const props = defineProps<{
  kind: Kind
  query: string
  filters?: Record<string, string>
  writable: boolean
  exportable: boolean
}>()
const emit = defineEmits<{ saved: [] }>()
type Format = 'csv' | 'xlsx'
type Change = { line: number; before: RecordRow | null; after: RecordRow }
type Preview = { previewId: string; total: number; changes: Change[] }
const catalog = computed(() => catalogs[props.kind])
const mode = shallowRef<'import' | 'export'>()
const pending = shallowRef(false)
const message = shallowRef('')
const file = shallowRef<File>()
const result = shallowRef<Preview>()
const reason = shallowRef('')
const page = shallowRef(1)
const blocked = shallowRef(false)
const scope = computed(
  () =>
    [
      props.query,
      ...catalog.value.fields
        .filter((f) => props.filters?.[f.id])
        .map((f) => f.label + ' ' + showField(f, props.filters!)),
    ]
      .filter(Boolean)
      .join(' · ') || '全部记录',
)
const current = computed(() => result.value?.changes.slice((page.value - 1) * 10, page.value * 10) ?? [])
const created = computed(() => result.value?.changes.filter((r) => !r.before).length ?? 0)
const endpoint = computed(() => '/api/ops/' + props.kind)
const controller = new AbortController()
onBeforeUnmount(() => controller.abort())

function reset() {
  result.value = undefined
  reason.value = ''
  page.value = 1
  message.value = ''
  file.value = undefined
  blocked.value = false
}
function open(next: 'import' | 'export') {
  reset()
  mode.value = next
}
function close() {
  if (pending.value) return
  mode.value = undefined
  if (blocked.value) emit('saved')
  reset()
}
async function download(format: Format) {
  if (pending.value || !props.exportable) return
  pending.value = true
  message.value = ''
  try {
    const query = new URLSearchParams({ ...props.filters, q: props.query, format })
    const res = await request(endpoint.value + '/export?' + query, { signal: controller.signal })
    const blob = await res.blob()
    if (controller.signal.aborted) return
    const link = document.createElement('a')
    link.download = props.kind + '.' + format
    link.href = URL.createObjectURL(blob)
    link.click()
    window.setTimeout(() => URL.revokeObjectURL(link.href), 1000)
    mode.value = undefined
  } catch (e) {
    message.value = errorText(e)
  } finally {
    pending.value = false
  }
}

function choose(e: Event) {
  reset()
  const chosen = (e.target as HTMLInputElement).files?.[0]
  if (!chosen) return
  if (!/\.(csv|xlsx)$/i.test(chosen.name) || !chosen.size || chosen.size > 2 * 1024 * 1024) {
    message.value = '请选择不超过 2 MiB 的非空 CSV 或 XLSX 文件'
    return
  }
  file.value = chosen
}
function contentOf(selected: File) {
  return new Promise<string>((resolve, reject) => {
    const reader = new FileReader()
    reader.onload = () => resolve(String(reader.result).split(',')[1])
    reader.onerror = () => reject(new Error('文件读取失败，请重新选择'))
    reader.readAsDataURL(selected)
  })
}
function changedFields(r: Change) {
  return catalog.value.fields.filter(
    (f) => !catalog.value.keys.includes(f.id) && r.before?.fields[f.id] !== r.after.fields[f.id],
  )
}
async function transfer() {
  if (!file.value || pending.value || blocked.value || !props.writable) return
  const prior = result.value
  if (prior && (!prior.previewId || !reason.value.trim())) return
  pending.value = true
  message.value = ''
  try {
    const content = await contentOf(file.value)
    const format = file.value.name.toLowerCase().endsWith('.csv') ? 'csv' : 'xlsx'
    const options = {
      method: 'POST',
      signal: controller.signal,
      body: JSON.stringify({
        format,
        content,
        previewId: prior?.previewId,
        reason: reason.value.trim(),
      }),
    }
    if (!prior) {
      result.value = await api<Preview>(endpoint.value + '/import/preview', options)
    } else {
      const { count } = await api<{ count: number }>(endpoint.value + '/import/apply', options)
      ElMessage.success(
        props.kind === 'price'
          ? count + ' 条价格已提交复核'
          : catalog.value.title + '已导入 ' + count + ' 条',
      )
      mode.value = undefined
      reset()
      emit('saved')
    }
  } catch (e) {
    message.value = errorText(e)
    if (prior) blocked.value = true
  } finally {
    pending.value = false
  }
}
</script>

<template>
  <el-button v-if="writable" :icon="Upload" @click="open('import')">导入</el-button>
  <el-button v-if="exportable" :icon="Download" @click="open('export')">导出</el-button>
  <el-dialog
    v-if="mode"
    :model-value="true"
    append-to-body
    :title="(mode === 'export' ? '导出' : '导入') + catalog.title"
    :width="mode === 'export' ? 'min(480px,94vw)' : 'min(850px,94vw)'"
    :close-on-click-modal="false"
    :close-on-press-escape="!pending"
    :show-close="!pending"
    @close="close"
  >
    <template v-if="mode === 'export'">
      <p class="scope">当前查询范围　{{ scope }}</p>
      <p class="muted">
        导出匹配的全部记录，最多 1,000 条，保留版本号。Excel 使用文本单元格，CSV 使用 UTF-8 编码。
      </p>
    </template>
    <template v-else>
      <p class="muted">
        上传 UTF-8 CSV 或单工作表 XLSX，最多 1,000 行、2 MiB。新增行版本填 0，修改保留原版本。日期使用
        YYYY-MM-DD，数字按文本填写。
      </p>
      <details>
        <summary>查看导入列和可选值</summary>
        <code>{{ [...catalog.fields.map((f) => f.id), 'version'].join(',') }}</code>
        <p v-for="f in catalog.fields" :key="f.id">
          {{ f.id }} · {{ f.label }}{{ catalog.keys.includes(f.id) ? '（业务键）' : ''
          }}{{ f.optional ? '（可空）' : ''
          }}<span v-if="f.choices"
            >　{{
              Object.entries(f.choices)
                .map(([k, v]) => k + ' ' + v)
                .join(' / ')
            }}</span
          >
        </p>
      </details>
      <input
        type="file"
        accept=".csv,.xlsx"
        aria-label="选择导入文件"
        :disabled="pending || blocked"
        @change="choose"
      />
      <template v-if="result">
        <div class="count" role="status">
          共 {{ result.total }} 行　新增 {{ created }}　修改 {{ result.changes.length - created }}　未变
          {{ result.total - result.changes.length }}
        </div>
        <template v-if="result.changes.length">
          <div class="scroll changes">
            <table aria-label="导入差异">
              <thead>
                <tr>
                  <th>行号</th>
                  <th>业务键</th>
                  <th>操作</th>
                  <th>字段</th>
                  <th>原值</th>
                  <th>新值</th>
                </tr>
              </thead>
              <tbody v-for="row in current" :key="row.line">
                <tr v-for="(f, i) in changedFields(row)" :key="f.id">
                  <template v-if="i === 0">
                    <td :rowspan="changedFields(row).length">{{ row.line }}</td>
                    <td :rowspan="changedFields(row).length">
                      {{ catalog.keys.map((id) => row.after.fields[id]).join(' / ') }}
                    </td>
                    <td :rowspan="changedFields(row).length">{{ row.before ? '修改' : '新增' }}</td>
                  </template>
                  <td>{{ f.label }}</td>
                  <td class="muted">{{ row.before ? showField(f, row.before.fields) : '—' }}</td>
                  <td>{{ showField(f, row.after.fields) }}</td>
                </tr>
              </tbody>
            </table>
          </div>
          <el-pagination
            v-if="result.changes.length > 10"
            v-model:current-page="page"
            size="small"
            :page-size="10"
            layout="prev,pager,next"
            :total="result.changes.length"
          />
          <p class="muted">
            仅保存以上变更，未列入文件的记录不受影响。预览 5 分钟内有效，任一行校验失败将整批取消。
          </p>
          <el-input
            v-model="reason"
            maxlength="200"
            aria-label="导入原因"
            placeholder="填写导入原因（必填）"
            :disabled="pending || blocked"
          />
        </template>
        <p v-else class="muted">全部记录与当前资料一致，无需导入。</p>
      </template>
    </template>
    <p v-if="message" class="negative" role="alert">{{ message }}</p>
    <template #footer>
      <div class="toolbar end">
        <el-button :disabled="pending" @click="close">{{ blocked ? '关闭并刷新' : '取消' }}</el-button>
        <template v-if="mode === 'export'">
          <el-button :disabled="pending" @click="download('csv')">导出 CSV</el-button>
          <el-button :loading="pending" type="primary" @click="download('xlsx')">导出 Excel</el-button>
        </template>
        <el-button
          v-else-if="!blocked"
          type="primary"
          :loading="pending"
          :disabled="!file || (!!result && (!result.previewId || !reason.trim()))"
          @click="transfer"
          >{{ result ? '确认导入' : '预览差异' }}</el-button
        >
      </div>
    </template>
  </el-dialog>
</template>
<style scoped>
p,
details,
input,
.count {
  font-size: 13px;
  margin: 0 0 12px;
  overflow-wrap: anywhere;
}
details {
  background: var(--soft);
  border-radius: 7px;
  padding: 9px 12px;
}
summary {
  cursor: pointer;
  color: var(--accent);
}
details p,
code {
  display: block;
  margin: 6px 0;
}
input {
  width: 100%;
  padding: 7px;
  border: 1px dashed var(--line);
  border-radius: 7px;
  color: var(--text);
}
input::file-selector-button {
  border: 0;
  padding: 6px 12px;
  border-radius: 5px;
  background: var(--hi);
  color: var(--accent);
  cursor: pointer;
}
.scope,
.count {
  font-weight: 550;
  color: var(--ink);
}
.changes {
  max-height: 35dvh;
  margin: 0 0 12px;
}
table {
  width: 100%;
  min-width: 600px;
  table-layout: fixed;
  border-spacing: 0;
  font-size: 13px;
  text-align: left;
}
th,
td {
  padding: 7px;
  border-bottom: 1px solid var(--line);
  overflow-wrap: anywhere;
}
th {
  position: sticky;
  top: 0;
  background: var(--soft);
  font-weight: 500;
}
th:first-child {
  width: 46px;
}
th:nth-child(3) {
  width: 58px;
}
td:last-child {
  font-weight: 550;
  color: var(--ink);
}
.el-pagination {
  margin-bottom: 10px;
}
.negative {
  margin-top: 10px;
}
</style>
