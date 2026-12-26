import { request } from '../api'
export async function downloadFile(path: string, name: string) {
  const file = await request(path)
  const href = URL.createObjectURL(await file.blob())
  const link = document.createElement('a')
  link.href = href
  link.download = name
  link.click()
  setTimeout(() => URL.revokeObjectURL(href), 30000)
}
