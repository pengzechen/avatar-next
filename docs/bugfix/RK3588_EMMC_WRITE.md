# RK3588 eMMC (DWC MSHC / SDHCI) 读写修复记录

状态：**已解决**。`/data` 以 ext4 rw 挂载，内核态和用户态都能读写，
大文件内容正确，跨断电重启数据保持。

## 验证结果

同一块板子上，正常上电（无需人工敲 U-Boot 命令）：

```text
[fs] data filesystem 'emmc' mounted at /data
md5sum /data/large.bin  -> 0a1a138af75c66b147cb33d85a42cea4   (512 KiB 模式)
md5sum /data/dd1m.bin   -> b6d81b360a5672d80c27430f39153e2c   (1 MiB 全零)
cat /data/rwtest.txt    -> emmc-rw-ok
```

断电 10 s 再上电，上面三个 md5/内容仍然一致；新建 `persist.txt`
再断电重启后仍在。`echo`、`mkdir`、`cp`、`dd` 均正常。

## 关键结论：卡必须由 U-Boot 初始化并“选中”，内核只继承

这块 RK3588 + eMMC 组合上，内核自己发 `CMD0/CMD1` 会停在
`CMD1 ocr=0x00008000`（busy 位不置起），之后整张卡不可用；
即使从 U-Boot 的 autoboot 前用 `go` 启动、U-Boot 没扫 eMMC，也一样。
反过来，U-Boot 初始化并选中卡后，内核**不再发** `CMD7/CMD16/CMD0/CMD6`
时，读写都正常。因此最终方案是：

1. `boot.scr` 在 `go` 之前执行：
   ```text
   pci enum
   mmc dev 0 0 1          # 选中 eMMC user area，high-speed
   mmc write 0x400000 34 1  # 一次分区外写，把卡/控制器留在可写状态
   go 0x400000
   ```
   `LBA 34` 在 GPT 分区外，写的是刚加载的内核前 512 B，安全。
2. 内核 `emmc_probe()` 里走 `EMMC_INHERIT_SELECTED` 路径：直接用 U-Boot
   留下的 RCA/selected 状态读 GPT、注册块设备、rw 挂载 `/data`，
   不 reset 控制器、不发 CMD7/CMD16。

`boot.cmd` 已更新，`tools/mk_bootscr.sh --platform rk3588-aarch64`
生成 `build/rk3588-aarch64/boot.scr`。

## 三个真正的驱动 bug

1. **SDMA 128 KiB 边界（DMA_END）没处理**  
   `EMMC_BLOCK_SIZE_REG=0x7200` 把 SDMA boundary 设为 128 KiB。
   当 DMA 缓冲跨过边界时控制器置 `INT_DMA_END` 并暂停，等驱动把
   SDMA 地址推到下一个边界。原实现只等 `XFER_CMPL`，于是：
   - 读：`int=0x08 (DMA_END)`、`PSTATE DAT active`，重试 3 次后 EIO；
   - 写：数据阶段“不启动”，卡停在 RCV/PROG，后续读写全挂。
   修复：`emmc_wait_xfer()` 里处理 `INT_DMA_END`：
   ```c
   g_sdma_cur = (g_sdma_cur & ~(128K-1)) + 128K;
   clear DMA_END; write SDMA_ADDR = g_sdma_cur; continue;
   ```
   与 U-Boot `sdhci_transfer_data()` 的行为一致。

2. **cache 范围尾部没对齐**  
   `clean_and_invalidate_dcache_range()` 从非对齐地址按 cache line
   步进，最后一个不完整 line 会漏掉。512 KiB 文件最后 24 B 写坏/读旧
   就是这个原因。修复：驱动里先把范围向下/向上取整到 cache line
   （`emmc_dma_clean()` / `emmc_dma_inval()`）。

3. **用户态缓冲直接做 DMA**  
   `read()/write()` 传给 lwext4 的是用户虚拟地址，`virt_to_phys()`
   拿不到正确物理地址，大文件用户态读 EIO。修复：`emmc_bdev_bread/
   bwrite()` 检测用户指针（`< 0xffff000000000000`）时先 bounce 到
   64 KiB 内核对齐缓冲，再走 DMA。

小文件（11 B）和 GPT/超级块读之所以一直“正常”，是因为它们不跨
SDMA 边界、且用的是内核缓冲；大文件/用户态才暴露全部三个问题。

## 代码位置

- `driver/blk/emmc_sdhci.c`
  - `EMMC_INHERIT_SELECTED` 的 probe 路径
  - `emmc_wait_xfer()` 的 `INT_DMA_END` 处理
  - `emmc_dma_clean()` / `emmc_dma_inval()`
  - `emmc_bdev_bread()` / `emmc_bdev_bwrite()` 的用户指针 bounce
- `platforms/rk3588-aarch64/boot.cmd`：eMMC prime + `go`
- `fs/init.c`：`/data` rw 挂载；`EMMC_RW_SELFTEST` 编译开关（默认 0）

## 构建 / 部署

```bash
make PLATFORM=rk3588-aarch64 LOG=info SMP=8 kernel
tools/mk_bootscr.sh --platform rk3588-aarch64
# 板上（rootfs 起来后，HTTP 服务器在 192.168.100.1:8080）
wget -O /boot/knew.bin http://192.168.100.1:8080/kernel_aarch64.bin
md5sum /boot/knew.bin   # 必须和 host 一致
mv /boot/knew.bin /boot/kernel_aarch64.bin
wget -O /boot/boot.scr http://192.168.100.1:8080/boot.scr
```

部署务必用临时文件 + `mv`，不要直接 `wget -O /boot/kernel_aarch64.bin`：
下载被中断会留下 0 字节内核，U-Boot `go` 后会在 0x400000 取到
`0xffffffff` 并反复 Synchronous Abort 重启。

## 恢复

- `/boot/kernel_aarch64.bin.good` 是旧 known-good 只读内核。
- U-Boot：
  ```text
  fatload mmc 1:1 0x400000 kernel_aarch64.bin.good
  fatwrite mmc 1:1 0x400000 kernel_aarch64.bin $filesize
  reset
  ```
- 任何写失败后，断电 **>= 10 s** 再上电，让 eMMC 退出 RCV/PROG 状态。

## 多块传输（CMD18/CMD25 + 手动 CMD12）

按 tgoskits 的做法实现，不再使用 CMD23：

- `EMMC_BLK_PAGES=64`（单次最多 32 KiB）；
- 读 `CMD18`、写 `CMD25`，置 `MULTI_BLK | BLK_CNT_EN | DMA`；
- 传输完成（`XFER_CMPL`）后发**手动 CMD12**（R1b），再 `emmc_wait_ready()`；
- 多块失败自动 `CMD12 + reset`，然后按单块重试，不会因为多块不稳导致
  `/data` 读写整体失败；
- 去掉了调试期每命令 1 ms 的 `WAIT_SEND_CMD` 延迟和写后 5 ms 延迟。

实测（同一张卡、正常上电、无人工命令）：

| 操作 | 单块（旧） | 多块（新） |
|---|---|---|
| 16 KiB `dd` | 1.9 s / 8.5 KB/s | ~0.02 s |
| 1 MiB `dd` | ~几十秒 | 1.26 s / 810 KB/s |
| 4 MiB `dd` | — | 3.6 s / 1.1 MB/s |
| 4 MiB 读 | — | 0.14 s / 28 MB/s（含 page cache） |

校验：4 MiB 全零文件 md5 `b5cfa9d6c8febd618f91ac2843d50a1c`，512 KiB
模式文件 md5 `0a1a138af75c66b147cb33d85a42cea4`，断电 10 s 重启后
两个 md5 都不变。

## 已知限制

- lwext4 的 `bwrite` 目前每次只下发 4 KiB（`cnt=8`），所以实际文件写
  仍是 4 KiB 一条 `CMD25`；驱动的 `EMMC_BLK_PAGES=64` 为更大的请求
  留了余量。要再提升，需要在 lwext4 block cache 或用驱动层连续写合并
  （需处理 journal 顺序/断电一致性，未做）。
- 启动流程强依赖 `boot.scr` 先 prime eMMC；如果直接 `go` 一个没有
  prime 过的内核，卡可能处于 idle，内核的 inherit-selected 路径会读
  GPT 失败。
