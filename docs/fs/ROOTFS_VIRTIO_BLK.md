# rootfs 两种模式：ramfs（ramblk）与 virtio-blk

QEMU 下现在可以用同一个 ext4 镜像，选择两种根文件系统后端：

```bash
# 1) 默认/显式 RAM 盘：镜像由 -device loader 预加载到 RAM
make PLATFORM=qemu-virt-x86_64 ROOTFS=ramfs kernel rootfs
make PLATFORM=qemu-virt-x86_64 ROOTFS=ramfs run-net

# 2) virtio-blk：镜像作为 QEMU 块设备挂给 guest
#    virtio 下 ROOTFS_IMG_MB 默认 2048（2 GiB），可用 -M 覆盖；
#    ramfs 下镜像必须等于 platform.conf 的 ROOTFS_SIZE_MB。
make PLATFORM=qemu-virt-x86_64 ROOTFS=virtio PYTHON_DEV=1 kernel rootfs
make PLATFORM=qemu-virt-x86_64 ROOTFS=virtio PYTHON_DEV=1 run-net
```

未指定 `ROOTFS=` 时沿用 `platform.conf` 的 `block.driver`（QEMU 当前是
`ramblk`），所以旧命令行为不变。

## QEMU 参数

`ROOTFS=ramfs`：

```
-device loader,file=rootfs.img,addr=<ROOTFS_PHYS_ADDR>,force-raw=on
```

`ROOTFS=virtio`：

```
-drive file=rootfs.img,if=none,id=rootfs,format=raw \
-device virtio-blk-device,drive=rootfs
```

**设备顺序很重要**：QEMU 的 virtio-mmio 槽位是从高地址往下分配的，网卡必须
先出现，才能保持 `eth.base`（x86 `0xfeb02e00`、aarch64 `0x0a003e00`、
riscv64 `0x10008000`）不变；块设备随后拿到下面一个槽。`run-net` 已经把
`QEMU_NET_FLAGS` 放在 `QEMU_ROOTFS_FLAGS` 前面。

## 把 GCC/G++ 和 Python 都放进 2G virtio 镜像

`GCC_DEV=1` 使用和 `../test_imgs/rootfs-x86_64-gcc.img` 相同的 Alpine musl
GCC overlay（GCC/G++ 13.2.1 + binutils + make），并自动装 `/root/demo`：

```bash
make PLATFORM=qemu-virt-x86_64 clean
make PLATFORM=qemu-virt-x86_64 ROOTFS=virtio ROOTFS_IMG_MB=2048 \
     PYTHON_DEV=1 GCC_DEV=1 kernel rootfs
make PLATFORM=qemu-virt-x86_64 ROOTFS=virtio ROOTFS_IMG_MB=2048 \
     PYTHON_DEV=1 GCC_DEV=1 run-net
```

guest 里：

```bash
gcc --version
g++ --version
make --version
cd /root/demo && make && ./hello && ./hello++
```

## 性能：4 KiB 块 + QEMU cache=unsafe

旧的 virtio 镜像用 ext4 **1 KiB 块**，QEMU 默认 `cache=writeback`；每个 1 KiB
脏页一次 virtio 请求，且 host 每次写约 3ms，`pip install pandas` 会到 300s。
现在：

- `ROOTFS=virtio` 默认 `ROOTFS_BLOCK_SIZE=4096`（ext4 4 KiB 块，一次请求
  覆盖 8 个 512B sector）；
- `QEMU_ROOTFS_CACHE` 默认 `unsafe`，跳过 host 每次写入同步；
- 仍保留 ext4 journal，正常 guest 关机/重启可用；`unsafe` 只影响 **host
  掉电**时的最近写入，开发镜像可以接受。要更强持久性：
  `QEMU_ROOTFS_CACHE=writeback`（会慢很多）。

实测 x86_64、2 GiB 镜像（4 KiB 块，GCC+Python）：

| 操作 | 时间 |
|---|---|
| 写 8 MiB | < 1s |
| 写 200 MiB | 10.7s（约 18.7 MiB/s） |
| 读 200 MiB | 0.26s（约 770 MiB/s） |
| `pip install pandas` | 约 160s（含 30MB 下载/解包；旧配置 307s） |

镜像几何（容量/块大小）变化会通过 `.rootfs-size-<arch>` 时间戳自动触发
rootfs 重建。

## 内核实现

- `driver/blk/virtio_blk.c`：MMIO transport、一个 virtqueue、同步
  `VIRTIO_BLK_T_IN/T_OUT`，一次最多 64 KiB bounce buffer；
- 驱动在 `DRV_PHASE_STORAGE` probe，注册为根 `ext4_blockdev`；
- `driver/storage/drivers.mk` 的 `BLOCK=virtio` 选择它；
- `mk/config.mk` 的 `ROOTFS=virtio` 自动把 `BLOCK` 设为 `virtio`。

## 差异和限制

- **写入行为**：ramblk 的写只改 guest RAM；virtio-blk 的写会真正写回宿主
  上的 `rootfs-<arch>.img`；
- **容量**：`ROOTFS=virtio` 默认生成 2 GiB 镜像（`ROOTFS_IMG_MB`，默认
  2048）；镜像大小变化会通过 `.rootfs-size-<arch>` 时间戳自动触发重建。
  `ROOTFS=ramfs` 时镜像大小仍必须等于 `platform.conf` 的 `ROOTFS_SIZE_MB`
  （QEMU loader 的物理预留），不允许单独放大。
- 当前 virtio-blk 走 **轮询 used ring**，没有注册中断；
- 只实现根盘需要的读写，没有 flush/discard/多队列；
- QEMU `microvm`/`virt` 的 virtio-blk 是 legacy v1 和 modern v2 都支持；
- `ROOTFS_MBR=1` 的 MBR 镜像目前仍按裸 ext4 挂载，virtio-blk 暂不扫描分区表。
