export const passwordPolicy = '密码至少 12 个字符且不超过 72 字节，须含字母和数字，不含空白或控制字符'

export function passwordError(password: string, confirmation: string) {
  if (
    Array.from(password).length < 12 ||
    new TextEncoder().encode(password).length > 72 ||
    !/\p{L}/u.test(password) ||
    !/\p{Nd}/u.test(password) ||
    /[\s\p{Cc}]/u.test(password)
  )
    return passwordPolicy
  if (password !== confirmation) return '两次输入的密码不一致'
  return ''
}
