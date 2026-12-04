# pip 安装 numpy 的 MemoryError：shared page 表和 mmap 重叠

## 现象

`pip install numpy` 下载完 17.1MB wheel 后，解包/安装阶段出现：

```
[mmap] shared page table full: pid=11 va=0x605ce000 pa=...
[mmap] anon non-fixed overlaps existing PTE: pid=11 va=0x5f5ce000 ...
[mmap] map failed: va=0x5f5ce000 flags=0x22
...
MemoryError
```

日志里同一 VA 反复出现，说明 mmap 失败后没有前进。

## 根因

1. `kernel/mm/shared_page.c` 的 `SHARED_PAGE_MAX` 只有 **4096**。
   numpy 17MB 的 wheel/文件映射超过 4096 个页，`shared_page_ref()` 在
   第 4097 个页返回 false，文件 mmap 失败。
2. `kernel/linux/mm/mmap.c` 的非固定 mmap 直接使用
   `shared_mmap_next()`，**不检查该 VA 是否已经有 PTE**。文件 mmap 在
   中途失败后，前面已经映射的页还留着，下一次 mmap 又拿到同一个 VA，
   于是不断报 overlap、map failed。

## 修复

- `SHARED_PAGE_MAX` 4096 → **16384**，覆盖 17MB 级别的映射；物理页记账
  仍然是按需分配。
- 新增 `mmap_find_gap()`：非固定 mmap 时如果 `mmap_next` 落在已有 PTE
  上（或越界），从 `heap_end` 开始扫描一段真正连续的未映射区间；
  匿名和文件映射都走这条路径。
- 失败重试时不会再把新页覆盖到旧 PTE 上。

## 验证

x86_64 guest，numpy 2.5.5（17.1MB）：

```bash
pip install --no-cache-dir numpy
```

不再出现 `shared page table full` / `anon non-fixed overlaps`，安装完成
（raw 进度从 0 递增到 17082560，RC=0）。
