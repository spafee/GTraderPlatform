import { computed, reactive, shallowRef } from 'vue'
import { statusLabel, type Account } from '../types'
import {
  batchRows,
  bindingDraft,
  defaultDraft,
  rateKeys,
  rates,
  terminalActions,
  type AccountGroup,
  type Bindings,
  type Directory,
  type DirectoryAction,
  type Template,
} from './directory'

interface Preview {
  path: string
  method: 'PUT' | 'POST'
  payload: object
  rows: { label: string; before?: string; after: string }[]
  items?: ReturnType<typeof batchRows>
}

function bindingRows(data: Bindings) {
  return [
    data.traders.join('、'),
    data.funds.join('、'),
    data.counters.map((c) => c.counter + ' · ' + c.external).join('\n'),
  ]
}

export function useDirectoryChange(action: DirectoryAction, directory: Directory) {
  const priorGroup = action.kind === 'group' ? action.group : undefined
  const priorTemplate = action.kind === 'template' ? action.template : undefined
  const group = reactive<AccountGroup>(
    priorGroup ? { ...priorGroup } : { name: '', kind: '自定义', parent: '', version: 0 },
  )
  const template = reactive<Template>(
    priorTemplate
      ? { ...priorTemplate }
      : {
          name: '',
          type: '模拟',
          level: '主账户',
          purpose: '交易账户',
          status: '已冻结',
          version: 0,
          ...defaultDraft,
        },
  )
  const batch = reactive({
    template: action.kind === 'batch' ? (action.template?.name ?? '') : '',
    group: '',
    parent: '',
    text: '',
  })
  const selectedTemplate = computed(() => directory.templates.find((t) => t.name === batch.template))
  const account =
    action.kind === 'bindings'
      ? action.profile.account
      : 'account' in action
        ? action.account
        : undefined
  const original = action.kind === 'bindings' ? action.profile.bindings : undefined
  const traders = shallowRef(original?.traders.join(' ') ?? '')
  const funds = shallowRef([...(original?.funds ?? [])])
  const counters = shallowRef(
    original?.counters.map((c) => c.counter + ' ' + c.external).join('\n') ?? '',
  )
  const source = shallowRef<Account>()
  const sourceID = shallowRef('')
  const reason = shallowRef('')
  const title = {
    group: priorGroup ? '编辑账户组' : '新增账户组',
    template: priorTemplate ? '编辑开户模板' : '新增开户模板',
    batch: '模板开户',
    bindings: '编辑绑定',
    copy: '复制模拟草稿',
    terminal: action.kind === 'terminal' ? terminalActions[action.action] : '',
  }[action.kind]

  function preview(): Preview {
    reason.value = reason.value.trim()
    if (!reason.value) throw new Error('请填写操作原因')
    const rows: Preview['rows'] = []
    function add(label: string, after: string, before?: string) {
      rows.push({
        label,
        after: after || '无',
        before: before === undefined || before === after ? undefined : before || '无',
      })
    }
    function draftRates(data: Template, old?: Template) {
      for (const key of rateKeys) add(rates[key], data[key] + '%', old && old[key] + '%')
    }
    if (account) {
      if (account.status === '已销户') throw new Error('已销户账户不可修改')
      add('账户', account.name + ' · ' + account.id + ' · v' + account.version)
    }
    switch (action.kind) {
      case 'group': {
        group.name = group.name.trim()
        if (!group.name || group.parent === group.name) throw new Error('请填写有效组名并核对上级')
        add('账户组', group.name)
        add('组织类型', group.kind, priorGroup?.kind)
        add('上级组', group.parent, priorGroup?.parent)
        if (priorGroup && !rows.some((r) => r.before)) throw new Error('没有需要保存的变更')
        return {
          path: '/api/account-groups',
          method: priorGroup ? 'PUT' : 'POST',
          payload: { ...group, reason: reason.value },
          rows,
        }
      }
      case 'template': {
        template.name = template.name.trim()
        if (!template.name) throw new Error('请填写模板名称')
        if (/^0(\.0+)?$/.test(template.marginRate)) throw new Error('保证金率必须大于零')
        add('模板', template.name)
        add('主子关系', template.level, priorTemplate?.level)
        if (template.purpose !== '交易账户') add('旧用途', template.purpose, priorTemplate?.purpose)
        add('类型', template.type, priorTemplate?.type)
        add('状态', statusLabel(template.status), priorTemplate && statusLabel(priorTemplate.status))
        draftRates(template, priorTemplate)
        if (priorTemplate && !rows.some((r) => r.before)) throw new Error('没有需要保存的变更')
        return {
          path: '/api/account-templates',
          method: priorTemplate ? 'PUT' : 'POST',
          payload: { ...template, reason: reason.value },
          rows,
        }
      }
      case 'batch': {
        const t = selectedTemplate.value
        if (!t || !batch.group) throw new Error('请选择模板及账户组')
        const parent = t.level === '子账户' ? batch.parent : ''
        if (t.level === '子账户' && !parent) throw new Error('请选择同组主账户')
        const items = batchRows(batch.text, batch.group, parent)
        add('模板', t.name + ' · v' + t.version)
        add('账户组', batch.group)
        if (parent) add('上级主账户', parent)
        add('主子关系', t.level)
        if (t.purpose !== '交易账户') add('旧用途', t.purpose)
        add('开户设置', [t.type, statusLabel(t.status)].join(' · '))
        draftRates(t)
        return {
          path: '/api/accounts/batch',
          method: 'POST',
          payload: { template: t.name, templateVersion: t.version, items, reason: reason.value },
          rows,
          items,
        }
      }
      case 'copy': {
        const from = source.value
        if (
          !from ||
          from.id !== sourceID.value ||
          from.id === action.account.id ||
          from.status === '已销户'
        )
          throw new Error('请选择有效来源账户')
        if (!rateKeys.some((key) => from[key] !== action.account[key]))
          throw new Error('来源与目标草稿相同')
        add('来源账户', from.name + ' · ' + from.id + ' · v' + from.version)
        draftRates(from, action.account)
        return {
          path: '/api/accounts/' + action.account.id + '/copy',
          method: 'POST',
          payload: {
            source: from.id,
            sourceVersion: from.version,
            version: action.account.version,
            reason: reason.value,
          },
          rows,
        }
      }
      case 'bindings': {
        const p = action.profile
        if (p.bindingsLocked) throw new Error('部分绑定超出可见范围，请联系全范围管理员')
        const next = bindingDraft(traders.value, [...funds.value], counters.value)
        if (next.funds.includes(p.account.id)) throw new Error('不可绑定账户自身')
        const before = bindingRows(p.bindings)
        bindingRows(next).forEach((value, i) =>
          add(['交易员编号', '资金账户', '柜台映射'][i], value, before[i]),
        )
        if (!rows.some((r) => r.before)) throw new Error('没有需要保存的变更')
        return {
          path: '/api/accounts/' + p.account.id + '/bindings',
          method: 'PUT',
          payload: { ...next, version: p.account.version, reason: reason.value },
          rows,
        }
      }
      case 'terminal': {
        const t = action.terminal
        add('模拟终端', t.name + ' · ' + t.id)
        add('操作', title)
        add(
          '模拟登录',
          action.action === 'disable'
            ? '禁用并下线'
            : action.action === 'enable'
              ? '允许登录，保持离线'
              : '结束当前登录',
        )
        return {
          path: '/api/accounts/' + action.account.id + '/terminals',
          method: 'POST',
          payload: {
            terminal: t.id,
            action: action.action,
            version: action.account.version,
            reason: reason.value,
          },
          rows,
        }
      }
    }
  }
  return {
    title,
    account,
    group,
    template,
    batch,
    selectedTemplate,
    traders,
    funds,
    counters,
    source,
    sourceID,
    reason,
    preview,
  }
}
