export function marketTime(zone: string) {
  try {
    const formatter = new Intl.DateTimeFormat('sv-SE', {
      timeZone: zone,
      year: 'numeric',
      month: '2-digit',
      day: '2-digit',
      hour: '2-digit',
      minute: '2-digit',
      second: '2-digit',
      timeZoneName: 'shortOffset',
    })
    return (raw?: string) => {
      if (!raw || raw.startsWith('0001-')) return '—'
      const time = Date.parse(raw)
      return Number.isFinite(time) ? formatter.format(time) : '不可用'
    }
  } catch {
    return () => '时区不可用'
  }
}
