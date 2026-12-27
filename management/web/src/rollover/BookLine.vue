<script setup lang="ts">
import { cents, type Book } from './model'
defineProps<{ book: Book; title: string }>()
</script>
<template>
  <section class="book">
    <strong>{{ title }} · 账户 {{ book.account }} · {{ book.currency }}</strong>
    <p class="num">
      权益 {{ cents(book.equity) }}　可用 {{ cents(book.available) }}　保证金 {{ cents(book.margin) }}
    </p>
    <p class="num">
      {{ book.contract }} 多仓 {{ book.lots }} 手 · 持仓价 {{ cents(book.priceTicks) }} · 乘数 100 ·
      参数版本 {{ book.revision }}
    </p>
    <p class="muted">结算回执 {{ book.receipt }}</p>
  </section>
</template>
<style scoped>
.book {
  line-height: 1.85;
  padding: 11px 14px;
  background: var(--soft);
  border-radius: 8px;
  font-size: 13px;
  overflow-wrap: anywhere;
}
</style>
