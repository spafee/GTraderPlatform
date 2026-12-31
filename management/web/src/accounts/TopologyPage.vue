<script setup lang="ts">
import { computed, shallowRef } from 'vue'
import { useRoute } from 'vue-router'
import { RefreshCw, Plus } from '@lucide/vue'
import { useRead } from '../useRead'
import { role, vendor, type Edit, type Topology, type Internal, type Family } from './topology'
import TopologyDialog from './TopologyDialog.vue'
import './topology.css'
const props = defineProps<{ page: string }>()
const external = computed(() => props.page === 'counter-accounts')
const route = useRoute()
const { data, error, refresh } = useRead<Topology>(shallowRef('/api/account-links'))
const query = shallowRef(''),
  edit = shallowRef<Edit>()
const account = computed(() => String(route.query.account ?? ''))
const original = computed(() => String(route.query.original ?? ''))
const matches = (...parts: string[]) =>
  parts.join(' ').toLowerCase().includes(query.value.trim().toLowerCase())
const people = computed(() => data.value?.accounts ?? [])
const byID = computed(() => new Map(people.value.map((a) => [a.id, a])))
const byOriginal = computed(
  () => new Map(people.value.filter((a) => a.original).map((a) => [a.original, a])),
)
const owners = computed(() => people.value.filter((a) => a.level === '主账户'))
const master = (a: Internal) => byID.value.get(a.parent || a.id)
const chosen = computed(() => byID.value.get(account.value) ?? byOriginal.value.get(original.value))
const group = computed(() => chosen.value && master(chosen.value))
const counter = computed(() => String(route.query.counter ?? ''))
const matchesCounter = (a: Internal) =>
  !counter.value || a.routes.some((r) => r.counter === counter.value)
const rows = computed(() => {
  const groups = new Map<string, Internal[]>()
  for (const a of people.value) {
    const id = a.parent || a.id
    const list = groups.get(id) ?? []
    if (a.parent) list.push(a)
    else list.unshift(a)
    groups.set(id, list)
  }
  return [...groups.values()]
    .filter(
      (list) =>
        matchesCounter(list[0]) &&
        list.some((a) => matches(a.name, a.group, a.id, a.original, ...a.routes.map((r) => r.counter))),
    )
    .flat()
})
const counters = computed(
  () =>
    data.value?.counters.filter((c) => matches(c.code, c.name, c.external, c.broker, vendor(c))) ?? [],
)
const summary = useRead<Family>(
  computed(() =>
    !external.value && group.value?.level === '主账户'
      ? '/api/account-links/family?account=' + group.value.id
      : '',
  ),
)
const family = computed(() => summary.data.value)
function close(reload: boolean) {
  edit.value = undefined
  if (reload) refresh()
}
</script>
<template>
  <div class="topology stack">
    <div class="toolbar">
      <el-input
        v-model="query"
        style="width: min(280px, 100%)"
        aria-label="筛选账户"
        clearable
        :placeholder="external ? '柜台名称、代码、期货公司或账号' : '主子账户、账户组、交易编号或柜台'"
      />
      <el-button :icon="RefreshCw" aria-label="刷新账户" @click="refresh" />
      <RouterLink v-if="counter" class="link" to="/account-links"
        >显示全部主账户 · 当前柜台 {{ counter }}</RouterLink
      >
      <span class="grow" />
      <RouterLink class="link" :to="external ? '/account-links' : '/counter-accounts'">{{
        external ? '账户关联' : '柜台账户'
      }}</RouterLink>
      <el-button
        v-if="external"
        type="primary"
        :disabled="!data"
        :icon="Plus"
        @click="edit = { kind: 'counter' }"
        >新增柜台账户</el-button
      >
      <RouterLink v-else class="link" to="/directory">开立内部账户</RouterLink>
    </div>
    <p v-if="error" role="alert" class="negative">{{ error }}</p>
    <p v-else-if="!data" class="loading">正在读取账户…</p>
    <template v-else>
      <section v-if="external" class="panel">
        <h2>柜台账户 · {{ counters.length }} <small>离线配置，不连接真实柜台</small></h2>
        <div class="overflow">
          <table aria-label="柜台账户">
            <thead>
              <tr>
                <th>名称 / 代码</th>
                <th>柜台</th>
                <th>期货公司代码</th>
                <th>交易账号</th>
                <th>登录账号</th>
                <th>配置</th>
                <th>连接状态</th>
                <th>关联主账户</th>
                <th>操作</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="c in counters" :key="c.code">
                <td>
                  <button class="link" @click="edit = { kind: 'counter', counter: c }">
                    {{ c.name }}
                  </button>
                  · {{ c.code }}
                </td>
                <td>{{ vendor(c) }}</td>
                <td>{{ c.broker }}</td>
                <td>{{ c.external }}</td>
                <td>{{ c.login }}</td>
                <td :class="{ positive: c.enabled }">{{ c.enabled ? '启用' : '停用' }}</td>
                <td>未连接</td>
                <td>
                  <RouterLink class="link" :to="{ path: '/account-links', query: { counter: c.code } }"
                    >{{
                      owners.filter((a) => a.routes.some((r) => r.counter === c.code)).length
                    }}
                    户</RouterLink
                  >
                </td>
                <td>
                  <button class="link" @click="edit = { kind: 'counter', counter: c }">编辑</button>
                  <button v-if="c.enabled" class="link" @click="edit = { kind: 'book', counter: c }">
                    资金与交易明细
                  </button>
                </td>
              </tr>
            </tbody>
          </table>
        </div>
        <p v-if="!counters.length" class="loading">
          {{
            query ? '没有匹配的柜台' : '请先新增期货公司的 CTP 或易盛交易账号，再为主账户设置市场路由。'
          }}
        </p>
        <p class="note">
          柜台总账按币种与内部账户分账核对。连接参数仅保存凭据引用，启用配置不会登录或发单。
        </p>
      </section>
      <template v-else>
        <section v-if="chosen" class="panel">
          <h2>
            {{ chosen.name }} · {{ chosen.id }}
            <small>{{ role(chosen) }} {{ chosen.parent ? ' · 所属主账户 ' + chosen.parent : '' }}</small
            ><RouterLink to="/account-links" class="link">收起</RouterLink>
          </h2>
          <div class="toolbar note">
            <RouterLink
              class="link"
              :to="{ path: '/directory', query: { account: chosen.id, edit: '1' } }"
              >调整主子关系</RouterLink
            >
            <RouterLink class="link" :to="{ path: '/funds', query: { account: chosen.id } }"
              >资金分配与划拨</RouterLink
            >
            <RouterLink class="link" :to="{ path: '/reconcile', query: { account: chosen.id } }"
              >资金对账</RouterLink
            >
            <RouterLink class="link" :to="{ path: '/mandates', query: { account: chosen.id } }"
              >交易权限</RouterLink
            >
            <RouterLink class="link" :to="{ path: '/rates', query: { account: chosen.id } }"
              >保证金与手续费</RouterLink
            >
            <RouterLink class="link" to="/trial">结算试算</RouterLink>
          </div>
          <p v-if="summary.error.value" class="negative note">{{ summary.error.value }}</p>
          <template v-if="family">
            <p class="note">
              主账户 {{ group?.id }} 与
              {{
                family.count - 1
              }}
              个子账户按币种分别汇总，每个账户只计一次。缺少账簿时仅显示已覆盖部分。
            </p>
            <div class="overflow">
              <table aria-label="主子账户资金汇总">
                <thead>
                  <tr>
                    <th>交易日</th>
                    <th>币种</th>
                    <th>已覆盖</th>
                    <th>权益</th>
                    <th>可用</th>
                    <th>保证金</th>
                    <th>手续费</th>
                    <th>盈亏</th>
                  </tr>
                </thead>
                <tbody>
                  <tr v-for="b in family.balances" :key="b.day + b.currency">
                    <td>{{ b.day }}</td>
                    <td>{{ b.currency }}</td>
                    <td :class="{ warn: b.books !== family.count }">
                      {{ b.books }} / {{ family.count }}
                    </td>
                    <td>{{ b.equity }}</td>
                    <td>{{ b.available }}</td>
                    <td>{{ b.margin }}</td>
                    <td>{{ b.fee }}</td>
                    <td>{{ b.pnl }}</td>
                  </tr>
                </tbody>
              </table>
            </div>
            <p class="note" v-if="family.missing || !family.positions?.length">
              持仓核对 · {{ family.missing ? '柜台明细不完整' : '暂无可核对的持仓' }}，不按零处理。
            </p>
            <div v-else class="overflow">
              <table aria-label="持仓核对">
                <thead>
                  <tr>
                    <th>市场</th>
                    <th>合约</th>
                    <th>方向</th>
                    <th>柜台分账合计</th>
                    <th>内部记录合计</th>
                    <th>数量比较</th>
                  </tr>
                </thead>
                <tbody>
                  <tr v-for="p in family.positions" :key="p.market + p.contract + p.side">
                    <td>{{ p.market }}</td>
                    <td>{{ p.contract }}</td>
                    <td>{{ p.side }}</td>
                    <td>{{ p.quantity ?? '缺记录' }}</td>
                    <td>{{ p.internal ?? '缺记录' }}</td>
                    <td>
                      {{
                        !p.internal || !p.quantity
                          ? '不可核对'
                          : p.internal === p.quantity
                            ? '相同'
                            : '有差异'
                      }}
                    </td>
                  </tr>
                </tbody>
              </table>
              <p class="note">按当日平台记录比较手数，未认证完整性，不作为结算凭据。</p>
            </div>
          </template>
        </section>
        <section class="panel">
          <h2>
            主子关系与柜台路由
            <small
              >{{ owners.length }} 个主账户 · {{ people.filter((a) => a.parent).length }} 个子账户</small
            >
          </h2>
          <div class="overflow">
            <table aria-label="主子关系与柜台路由">
              <thead>
                <tr>
                  <th>内部账户</th>
                  <th>编号</th>
                  <th>关系</th>
                  <th>上级主账户</th>
                  <th>状态</th>
                  <th>交易方式</th>
                  <th>市场 → 柜台</th>
                  <th>交易编号</th>
                  <th>操作</th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="a in rows" :key="a.id" :class="{ selected: chosen?.id === a.id }">
                  <td>
                    <RouterLink class="link" :to="{ path: '/account-links', query: { account: a.id } }"
                      >{{ a.parent ? '└　' : '' }}{{ a.name }}</RouterLink
                    >
                  </td>
                  <td>{{ a.id }}</td>
                  <td>{{ role(a) }}</td>
                  <td>{{ a.parent || '—' }}</td>
                  <td>{{ a.status }}</td>
                  <td>{{ a.parent ? '继承主账户' : a.direct ? '允许直交' : '未开直交' }}</td>
                  <td>
                    <span v-for="r in master(a)?.routes" :key="r.market" class="pair"
                      >{{ r.market }} → {{ r.counter }}</span
                    >{{ !master(a)?.routes.length ? '未配置' : '' }}
                  </td>
                  <td>
                    <RouterLink
                      v-if="a.original"
                      class="link"
                      :to="{ path: '/accounts', query: { portfolio: 'run', id: a.original } }"
                      >{{ a.original }}</RouterLink
                    ><template v-else>—</template>
                  </td>
                  <td>
                    <button
                      v-if="a.level === '主账户'"
                      class="link"
                      @click="edit = { kind: 'route', master: a }"
                    >
                      配置路由
                    </button>
                    <RouterLink
                      class="link"
                      :to="{ path: '/directory', query: { account: a.id, edit: '1' } }"
                      >{{ a.parent ? '调整归属' : '编辑账户' }}</RouterLink
                    >
                    <RouterLink class="link" :to="{ path: '/account-links', query: { account: a.id } }"
                      >查看汇总</RouterLink
                    >
                  </td>
                </tr>
              </tbody>
            </table>
          </div>
          <p v-if="!rows.length" class="loading">
            {{
              !people.length
                ? '请先开立内部主账户。'
                : counter
                  ? '暂无关联主账户，清除筛选后可配置路由。'
                  : '没有匹配的内部账户'
            }}
          </p>
          <p class="note">
            按市场为主账户选择柜台。子账户继承路由，资金、持仓、保证金与手续费按户核算。<RouterLink
              class="link"
              to="/reference"
              >维护市场和币种</RouterLink
            >
          </p>
        </section>
        <section v-if="data.run" class="panel" :style="{ order: original ? -1 : undefined }">
          <h2>
            <span>核账交易编号</span
            ><small>批次 {{ data.run }} · {{ data.originals.length }} 个编号</small>
          </h2>
          <p class="note">同一批次内逐户关联。仅供核对，保留原始单位，不导入余额或授予权限。</p>
          <div class="overflow">
            <table aria-label="核账交易编号">
              <thead>
                <tr>
                  <th>交易编号</th>
                  <th>对应内部账户</th>
                  <th>交易记录</th>
                  <th>操作</th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="id in data.originals" :key="id" :class="{ selected: id === original }">
                  <td>{{ id }}</td>
                  <td>{{ byOriginal.get(id)?.name ?? '未关联' }} {{ byOriginal.get(id)?.id }}</td>
                  <td>
                    <RouterLink class="link" :to="{ path: '/accounts', query: { portfolio: 'run', id } }"
                      >资金、委托、成交与持仓</RouterLink
                    >
                  </td>
                  <td>
                    <button
                      class="link"
                      @click="edit = { kind: 'source', original: id, account: byOriginal.get(id) }"
                    >
                      {{ byOriginal.has(id) ? '解除关联' : '关联内部账户' }}
                    </button>
                  </td>
                </tr>
              </tbody>
            </table>
          </div>
          <p class="note" v-if="!data.originals.length">当前无可用的已核账编号。</p>
        </section>
      </template>
      <TopologyDialog v-if="edit" :action="edit" :data="data" @close="close" />
    </template>
  </div>
</template>
