/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   rtw89_noop.h — 语义不完整的 Linux API（集中审计）

   这里集中放“让上游能编译、但当前实现没有真实语义”的宏。它们原来散在
   rtw89_os.h 的 6 个位置，出问题时很难一眼看全。单独成文件后，审计表
   就是这一张：

   | 符号组                          | 为什么可以空                     | 什么时候必须补                     |
   |---------------------------------|----------------------------------|------------------------------------|
   | might_sleep / lockdep_* / RTNL  | 没有 lockdep、没有 RTNL 锁       | 引入锁校验或 RTNL 时               |
   | EXPORT_SYMBOL / MODULE_*        | 静态链接，没有模块加载器         | 支持模块化时                       |
   | rcu_* / synchronize_rcu         | 没有 RCU，读侧由单线程/锁保护     | 引入 RCU 或并发读时                |
   | schedule/queue/cancel work      | 没有 workqueue 调度器            | 实现 delayed work / coex 时        |
   | alloc_workqueue                 | 返回一个哨兵指针，不分配         | 同上                               |
   | devm_*                          | 没有 devm 资源管理               | 需要自动释放资源时                 |
   | request_irq / tasklet / napi_*  | polling 模式，没有 IRQ/NAPI      | 改成中断驱动时                     |
   | rtnl_lock/unlock                | 没有 RTNL                        | 同上                               |

   注意：这张表只覆盖“完全空”的入口。同类的近似实现还有——IS_ERR() 恒 0、
   PTR_ERR() 恒 -1、atomic_t 不是原子、BUILD_BUG_ON 不检查、WARN_ON 只打
   日志——它们仍留在各自子系统头里，改的时候一起考虑。

   热路径（BH/NAPI）的空实现不打印；语义不完整的地方在 .c 里用 WARN_ONCE。
*/

#ifndef RTW89_NOOP_H
#define RTW89_NOOP_H

/*
   空动作：集中表示“这个 Linux API 对当前实现没有动作”。
   用它代替每个宏各写一遍 do { } while (0)，便于搜索/审计。
*/
#define RTW89_NOOP() ((void)0)

/* ── 空实现：调试/锁断言（没有 lockdep/RTNL） ───────────────── */
/*
   might_sleep/lockdep/ASSERT_RTNL 只用于上游标注“这里可能睡眠/持锁”，
   Avatar 没有 lockdep 和 RTNL，保留为空宏；不要把它们当成运行时检查。
*/
#define might_sleep()          RTW89_NOOP()
#define lockdep_assert_held(l) RTW89_NOOP()
#define ASSERT_RTNL()          RTW89_NOOP()

/* ── 空实现：模块/导出（静态链接，模块元数据全部丢弃） ───────── */
#define EXPORT_SYMBOL(s)
#define EXPORT_SYMBOL_GPL(s)
#define THIS_MODULE NULL
#define MODULE_LICENSE(l)
#define MODULE_DESCRIPTION(d)
#define MODULE_AUTHOR(a)
#define MODULE_DEVICE_TABLE(t, n)
#define MODULE_FIRMWARE(f)
#define MODULE_PARM_DESC(a, b)
#define module_param(n, t, p)
#define module_param_named(a, b, c, d)
#define module_init(f)
#define module_exit(f)
#define KBUILD_MODNAME "rtw89"

/* ── 空实现：电源管理（没有 suspend/resume） ──────────────────── */
/*
   rtw89/pci.c 的 PM 表 (`SIMPLE_DEV_PM_OPS(rtw89_pm_ops, ...)`) 在 Linux 里
   定义 struct dev_pm_ops 对象并注册到 pci_driver。Avatar 不做 PM，也没有
   struct dev_pm_ops，所以整条语句展开为空；与之配对的
   EXPORT_SYMBOL(rtw89_pm_ops) 也已经是空宏。
*/
#define SIMPLE_DEV_PM_OPS(name, suspend_fn, resume_fn)

/* ── 空实现：RCU（没有 RCU，读侧由单线程/锁保护） ─────────────── */
#define rcu_dereference(p)       (p)
#define rcu_assign_pointer(p, v) ((p) = (v))
#define rcu_read_lock()          RTW89_NOOP()
#define rcu_read_unlock()        RTW89_NOOP()
#define synchronize_rcu()        RTW89_NOOP()

/* ── 空实现：workqueue（schedule 不排队，cancel/flush no-op） ── */
/*
   当前没有 delayed work 调度器：schedule/queue 返回 0，cancel/flush 只是
   让上游 deinit/coex 流程继续。coex/ps 的 delayed work 不会真的执行；
   将来做 AP/coex 时必须补一个真正的 workqueue。
*/
#define INIT_WORK(w, f) \
    do { \
        (w)->func = (f); \
        (w)->scheduled = 0; \
    } while (0)
#define INIT_DELAYED_WORK(w, f) \
    do { \
        (w)->work.func = (f); \
        (w)->delay_ms = 0; \
    } while (0)
/* Linux 里返回 bool；这里没有队列，值恒丢弃（当前调用点都不看返回值）。 */
#define schedule_work(w)            ((void)0)
#define schedule_delayed_work(w, d) ((void)0)
#define queue_work(q, w)            ((void)0)
#define queue_delayed_work(q, w, d) ((void)0)
#define mod_delayed_work(q, w, d)   ((void)0)
#define cancel_work_sync(w)         RTW89_NOOP()
#define cancel_delayed_work_sync(w) RTW89_NOOP()
#define flush_work(w)               RTW89_NOOP()
#define flush_workqueue(q)          RTW89_NOOP()
#define destroy_workqueue(q)        RTW89_NOOP()
#define alloc_workqueue(...)        ((struct workqueue_struct *)1)

/* ── 空实现：devm（没有 devm 资源管理） ─────────────────────── */
/*
   devm_* 直接转发到非 devm 版本；devm_ioremap 返回恒等 VA；
   devm_ioremap_resource 没有 resource tree，返回 NULL。当前 probe
   不走这些分支，别把返回 NULL 当成“资源已映射”。
*/
#define REGULATOR_SUPPLY(name, dev)     0
#define devm_kzalloc(dev, sz, g)        kzalloc(sz)
#define devm_kfree(dev, p)              kfree(p)
#define devm_ioremap(dev, addr, len)    ((void *)(uintptr_t)(addr))
#define devm_ioremap_resource(dev, res) NULL

/* ── 空实现：IRQ/tasklet/NAPI/netdev（polling，没有 IRQ） ─────── */
/*
   request_irq/devm_request_irq 返回 -1 表示“没有中断可用”；
   free/enable/disable 是配对 no-op。tasklet/NAPI/netif 都不跑，
   RX 由 net-poll 手动 poll；没有 RTNL 锁。

   注意：上游实际走的是 devm_request_threaded_irq()，它在 linux_rt.c
   里返回 0（未注册 handler）；这里的 -1 只给 legacy 分支用。
*/
#define devm_request_irq(...) (-1)
#define request_irq(...)      (-1)
#define free_irq(...)         RTW89_NOOP()
#define enable_irq(...)       RTW89_NOOP()
#define disable_irq(...)      RTW89_NOOP()
#define tasklet_init(...)     RTW89_NOOP()
#define tasklet_schedule(...) RTW89_NOOP()
#define tasklet_kill(...)     RTW89_NOOP()
#define napi_enable(...)      RTW89_NOOP()
#define napi_disable(...)     RTW89_NOOP()
#define napi_schedule(...)    RTW89_NOOP()
#define netif_napi_add(...)   RTW89_NOOP()
#define netif_napi_del(...)   RTW89_NOOP()
#define eth_hw_addr_set(...)  RTW89_NOOP()
#define SET_NETDEV_DEV(...)   RTW89_NOOP()
#define rtnl_lock()           RTW89_NOOP()
#define rtnl_unlock()         RTW89_NOOP()

#endif /* RTW89_NOOP_H */
