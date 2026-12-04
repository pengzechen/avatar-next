# mutex 等待队列损坏导致内核 #PF（select/dropbear）

## 现象

在 SMP=4 的 x86_64 guest 上，dropbear 执行 `select()` 时内核异常：

```
CPU exception #14 at RIP=...mutex_lock+0xd2
CR2 = 0x8, Error code P=0 W=1
BACKTRACE:
  mutex_lock
  ksock_poll_readable
  socket_file_poll
  select_handler
```

反汇编显示 `mutex_lock()` 在 `list_insert_last()` 里执行
`mov %rcx,0x8(%rsi)`，`rsi = list->last = NULL`；即
`mutex->wait_queue` 的 `count != 0` 但 `last == NULL`。

## 根因

`mutex_lock()` 的等待路径会把自己的 `task->wait_node` 插入
`mutex->wait_queue`。正常唤醒路径是 `mutex_unlock()` 先
`list_delete_first()` 再 `task_unblock()`；但在
`select()/poll()` 这种“暂时让出后重新检查”的路径上，任务可能在还没
真正切出、节点仍在队列中时再次进入 `mutex_lock()`，重复
`list_insert_last(&wait_queue, &cur->wait_node)` 会破坏
`count/last` 的一致性（同一个 node 被插入两次），下一次插入就写
`NULL+8`。

## 修复

`kernel/task/mutex.c` 在插入前检查：

```c
if (!list_contains(&mutex->wait_queue, &cur->wait_node))
    list_insert_last(&mutex->wait_queue, &cur->wait_node);
```

这样重复进入等待路径时不会破坏链表；正常唤醒仍由 unlock 删除节点。

## 验证

- `SMP=4` 内核 + 2 worker gunicorn + 连续 50 次 `/api/info`
  + dropbear 并发连接，未再出现 `mutex_lock`/`list_insert_last` 异常。
- 同一镜像在 SMP=1 下也正常。

注意：这是“防御重复插入”的修复；如果后续看到 count/last 仍不一致，
应继续查是否有其它等待队列复用 `wait_node` 的路径。
