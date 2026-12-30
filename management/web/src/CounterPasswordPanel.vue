<script setup lang="ts">
// Scope: docs/interfaces/OFFLINE_COUNTERS_V1.md. An account binding or a
// simulated login response cannot authorize a password change.
const limits = [
  ['CTP', '仅校验模拟认证和登录回报，未接入交易或资金密码修改。'],
  ['境外易盛 TAP', '仅核验交易和行情登录状态，未接入改密请求。'],
  ['IBKR', '仅重放模拟回调，未连接 TWS 或 IB Gateway。'],
  ['CQG', '离线 WebAPI 未实现登录报文和凭据处理。'],
  ['FIX 4.4', '当前约定的报文范围不含密码修改。'],
]
</script>

<template>
  <section class="panel counter-password" aria-labelledby="counter-password-title">
    <div class="phead">
      <h2 id="counter-password-title">柜台密码</h2>
      <span>离线模式 · 暂不支持修改</span>
    </div>
    <p>修改管理端登录密码不会更改柜台密码。工作台不接收柜台密码。</p>
    <details>
      <summary>查看各柜台的接口限制</summary>
      <dl>
        <div v-for="[name, reason] in limits" :key="name">
          <dt>{{ name }}</dt>
          <dd>{{ reason }}</dd>
        </div>
      </dl>
    </details>
  </section>
</template>

<style scoped>
.counter-password {
  margin-top: var(--gap);
  padding-bottom: 14px;
  font-size: 13px;
  color: var(--text);
}
h2 {
  color: var(--ink);
}
span {
  color: var(--warn);
}
p,
details {
  padding: 0 var(--pad);
}
summary {
  margin-top: 8px;
  color: var(--accent);
  cursor: pointer;
}
dl {
  margin: 10px 0 0;
}
dl div {
  display: grid;
  grid-template-columns: 110px 1fr;
  border-top: 1px solid var(--line);
  padding: 8px 0;
}
dt {
  font-weight: 600;
}
dd {
  margin: 0;
}
@media (max-width: 480px) {
  dl div {
    grid-template-columns: 1fr;
    gap: 3px;
  }
}
</style>
