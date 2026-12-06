# RK3588 / Orange Pi 5 Plus 官方 Linux 参考

完整说明、源码、Image 和 DTB 在：

```text
build/orangepi-linux-rk3588/
```

入口文档：

- [build/orangepi-linux-rk3588/README.md](../../build/orangepi-linux-rk3588/README.md)

用于：

- RK3588 `pcie2x1l0`、ITS、MSI 的硬件基线；
- 对照 RTL8852BE 或其他 PCIe 驱动的 Linux 初始化/中断流程；
- 需要确认“硬件能力是否正常”时，先启动官方 Linux 复现。

注意：`build/orangepi-linux-rk3588/bin/Image` 不是 Avatar 的默认启动镜像；
Avatar 仍由 `/boot/boot.scr` 加载 `/boot/kernel_aarch64.bin`。
