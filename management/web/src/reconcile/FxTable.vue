<script setup lang="ts">
import { money } from '../format'
import type { Book } from './model'
defineProps<{ book: Book }>()
</script>
<template>
  <div class="scroll">
    <table class="figures" aria-label="本位币折算与汇兑损益">
      <thead>
        <tr>
          <th>币种</th>
          <th>开账现金</th>
          <th>当前余额</th>
          <th>当前权益</th>
          <th>前日结算汇率</th>
          <th>当日结算汇率</th>
          <th>余额折合 CNY</th>
          <th>权益折合 CNY</th>
          <th>重估损益 CNY</th>
        </tr>
      </thead>
      <tbody>
        <tr v-for="r in book.items" :key="r.currency">
          <td>{{ r.currency }}</td>
          <td>{{ r.opening ?? '—' }}</td>
          <td>{{ r.fields.balance }}</td>
          <td>{{ r.fields.equity }}</td>
          <td>
            {{ r.currency === 'CNY' ? '本币' : (r.prior ?? '不可用') }}
            <small v-if="r.priorVersion" class="muted">v{{ r.priorVersion }}</small>
          </td>
          <td>
            {{ r.currency === 'CNY' ? '本币' : (r.rate ?? '不可用') }}
            <small v-if="r.rateVersion" class="muted">v{{ r.rateVersion }}</small>
          </td>
          <td>{{ money(r.baseBalance) }}</td>
          <td>{{ money(r.baseEquity) }}</td>
          <td>{{ r.currency === 'CNY' ? '不适用' : money(r.fx, true) }}</td>
        </tr>
      </tbody>
    </table>
  </div>
  <div class="hint">
    <p v-for="r in book.items.filter((x) => x.missing)" :key="r.currency" class="warn">
      {{ r.currency }} · {{ r.missing }}
    </p>
    <p>
      按 {{ book.day }} 对人民币直接结算汇率折算。重估损益 = 外币开账现金 ×（当日结算汇率 − 前一自然日
      {{ book.previous }} 结算汇率）。节假日也不回退。合计按未舍入金额汇总后取整。
    </p>
  </div>
</template>
