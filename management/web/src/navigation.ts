import {
  LayoutDashboard,
  UsersRound,
  ChartColumn,
  ShieldCheck,
  CalendarDays,
  Landmark,
  Database,
  SlidersHorizontal,
  ScrollText,
} from '@lucide/vue'
export const pages = [
  { section: '工作台', id: 'home', title: '系统总览', icon: LayoutDashboard },
  { section: '工作台', id: 'accounts', title: '账户管理', icon: UsersRound },
  { section: '工作台', id: 'stats', title: '资金统计', icon: ChartColumn },
  { section: '运营管理', id: 'risk', title: '风险监控', icon: ShieldCheck },
  { section: '运营管理', id: 'reference', title: '基础数据', icon: Database },
  { section: '运营管理', id: 'calendar', title: '交易日历', icon: CalendarDays },
  { section: '运营管理', id: 'settlement', title: '结算中心', icon: Landmark },
  { section: '系统', id: 'parameters', title: '系统参数', icon: SlidersHorizontal },
  { section: '系统', id: 'audit', title: '操作日志', icon: ScrollText },
]
