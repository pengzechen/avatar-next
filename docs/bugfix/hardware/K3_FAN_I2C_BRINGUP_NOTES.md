# K3 风扇 / I2C6 调试记录

> 板子：SpacemiT K3 CoM260 IFX（8×X100 RVA23）
> 目标：让 Avatar 启动后风扇不要一直全速
> 结论：风扇由 **Sensylink CTF2301**（LM63 兼容的 I2C 风扇控制器）驱动，
> 挂在 **I2C6** 上。内核在 `platform_board_init()` 里用轮询方式初始化
> I2C6、把 CTF2301 设成手动模式并写低占空比。

这篇记录的是**调试过程里踩过的坑**，以及将来做 GPIO / I2C / PWM 驱动时
可以直接复用的寄存器事实和排查方法。

---

## 1. 硬件事实

| 项 | 值 |
| --- | --- |
| 风扇控制器 | Sensylink CTF2301，I2C 地址 **0x4c**，LM63 寄存器布局 |
| I2C 总线 | I2C6，控制器基址 **0xD4018800**，compatible `spacemit,k3-i2c` / `spacemit,k1-i2c` |
| I2C 引脚 | **pin7 = SCL，pin8 = SDA，function 6** |
| pinctrl | 基址 **0xD401E000**；K3 的 pin→offset 是 `pin << 2`（pin ≤ 130） |
| pad 配置 | `0xD00E`：mux[2:0]=6、drive[12:9]=8、PULL_EN+PULLUP（bit15/14） |
| IO 电源域 | GPIO1（pin 0..20）= 3.3V；APBC ASAR 解锁后写 `0xD401E804` |
| I2C6 时钟 | APBC **0xD4015060**：bit0 总线时钟、bit1 功能时钟、bit2 复位 |
| 功能时钟父时钟 | mux[6:4] 选择；mux=0 → `pll1_d78_31p5`，由 **MPMU_ACGR(0xD4051024) bit6** 门控 |
| CTF2301 控制寄存器 | `CONFIG_FAN(0x4A)`：bit5=0x20 手动模式（PWM 可写）<br>`PWM_VALUE(0x4C)`：0..255，0 停转、255 全速 |
| vendor Linux 空载值 | `pwm1 = 60`，`fan1_input ≈ 3463 RPM` |

vendor Linux 里可以这样确认（用于和内核对比）：

```sh
for z in /sys/class/thermal/thermal_zone*; do echo "$z $(cat $z/type) $(cat $z/temp)"; done
cat /sys/class/hwmon/hwmon7/pwm1 /sys/class/hwmon/hwmon7/fan1_input
find /proc/device-tree -iname '*ctf*' -o -iname '*fan*'
```

---

## 2. 调试过程（按踩坑顺序）

### 2.1 先确认“是不是 SoC PWM”

`/sys/class/pwm` 是空的，`hwmon7` 的名字是 `ctf2301` —— 说明风扇不是
SoC 的 PWM 通道，而是 I2C 风扇芯片。**先看 hwmon / DT，再决定写哪类驱动**，
否则会在 PWM 控制器上白找一圈。

### 2.2 I2C 写“返回成功”但风扇没反应：ITE 是粘滞的 W1C 位

第一版实现直接轮询 `ISR.ITE`（TX buffer empty），没有先清它。
结果读到的永远是**上一次**留下的“已空”，于是字节根本没发出去，
函数却一路返回成功。

正确做法（U-Boot `drivers/i2c/k1_i2c.c` 的顺序）：

```text
等 ISR.IBB 清零
清 START/STOP
写 IDBR
置 START/STOP（按需）
清 ALDIE
置 TB
等 ISR.ITE 置位
写 1 清 ISR.ITE        ← 关键
等 ISR.ACKNAK 清零（收到 ACK）
```

**教训**：W1C 状态位一定“等置位 → 写 1 清 → 再等下一个事件”，
否则会把旧状态当成本次传输完成。

### 2.3 缺控制器内部 unit reset

K1/K3 的 I2C 控制器需要先做一次内部复位：

```text
清 IUE → 置 UR(bit10) → 等 100µs → 清 IUE
→ 写 ICR_INIT → 写 ISR 清状态 → 置 IUE → 等 100µs
```

只写 TB 的话，控制器可能停在“寄存器可读写、状态机不动”的状态，
表现为 `ITE` 永远等不到（我们最初的 `rc=-2`）。

### 2.4 APBC 时钟 + 父时钟，两个都要开

`0xD4015060` 读出来 `0x3`（bit0/bit1 已置位）**不代表时钟在跑**：
功能时钟的父时钟 `pll1_d78_31p5` 还有一道 `MPMU_ACGR bit6` 门控。
U-Boot 的 clk 框架在 probe 时会沿父链把它们打开；内核里没有 clk 框架，
必须手动置位：

```c
v = read32(mpmu + 0x1024);            /* MPMU_ACGR */
write32(v | (1 << 6) | (1 << 7), mpmu + 0x1024);
```

只开叶子门的表现是：寄存器读写正常、`ICR/ISR/IBMR` 和 U-Boot 一模一样，
但 `TB` 之后 `ITE` 就是不来。

### 2.5 还差一个 APBC 复位脉冲

U-Boot 的 `k1_i2c_probe()` 里有 `reset_assert()` / `reset_deassert()`，
对应 APBC `0xD4015060` 的 **bit2**。内核只做控制器内部 `UR` 不够，
要补一次：

```c
write32(v | (1u << 2), apbc + 0x60);  /* assert */
k3_delay_us(10);
write32(v & ~(1u << 2), apbc + 0x60); /* deassert */
k3_delay_us(10);
```

### 2.6 最大的坑：板子没有彻底断电

这是最容易被误判成“驱动写错了”的一条：

- 同样的代码，有时 `rc=-2`（ITE 等不到），有时完全正常；
- 在 U-Boot 里手动 `i2c mw` 也时好时坏；
- 最后发现：**开发板只是 warm reset（按复位键 / `reboot`），没有彻底断电**。
  CTF2301 是常供电的，I2C 控制器/总线会停在上一次传输的中间状态，
  warm reset 清不掉；**必须拔电彻底断电**再上电，总线才恢复。

以后遇到“I2C 时好时坏、换代码也没规律”，第一件事是**彻底断电**，而不是改时序。

### 2.7 顺带：U-Boot 里 `i2c mw` 报 -1

U-Boot 上电默认总线是 bus 0，`0x4c` 在 bus 6 上，直接敲会报
`Error writing the chip: -1`（NACK）。先 `i2c dev 6`：

```text
i2c bus
i2c dev 6
i2c probe
i2c md 0x4c 0 4
i2c mw 0x4c 0x4c 0x3c
```

---

## 3. 最终实现

在 `platforms/k3-riscv64/platform.c` 的 `platform_board_init()` 里
（由 `platform_early_init()` 在串口、看门狗之后调用）：

1. **IO 电源域**：APBC ASAR 解锁（`0x50=0xBABA`、`0x54=0xEB10`），
   写 `0xD401E804 = 0`（GPIO1 域 3.3V）；
2. **pinmux**：`0xD401E01C` / `0xD401E020` 写 `0xD00E`；
3. **APBC TWSI6**：`0xD4015060 |= 0x3`，再做 bit2 复位脉冲；
4. **父时钟**：`0xD4051024 |= (1<<6)|(1<<7)`；
5. **I2C6 控制器**：轮询模式，标准模式 100kHz，参数取自 U-Boot：
   `ICR_INIT=0x00786000`、`ILCR=0x082CBB56`、`IWCR=0x0000143A`、`IRCR=0x109`；
6. **CTF2301**：写 `0x4A=0x20`（手动模式）、`0x4C=16`（≈6%，静音档），
   再读回校验，成功打一行：

```text
[fan] CTF2301 @ I2C6: manual PWM=16 (quiet)
```

失败只打 `KLOG_WARN`，不阻塞启动（I2C 不通时风扇保持默认全速）。

---

## 4. 给未来 GPIO / I2C / PWM 驱动的建议

### 4.1 寄存器定义直接抄 vendor 源码

K3 的 vendor Linux 源码（`spacemit-com/linux`，`master` 分支）里有一手定义：

| 文件 | 用途 |
| --- | --- |
| `drivers/clk/spacemit/ccu-k3.c` | 各外设的时钟门控/mux/父时钟 |
| `include/soc/spacemit/k3-syscon.h` | APBC/MPMU 寄存器偏移（如 `TWSI6_CLK_RST=0x60`、`MPMU_ACGR=0x1024`） |
| `drivers/reset/spacemit/reset-spacemit-k3.c` | 复位位（TWSI6 是 `CLK_RST` 的 bit2） |
| `drivers/pinctrl/spacemit/pinctrl-k1.c` | K3 pad 偏移 `pin<<2`、字段布局、IO 电源域 |
| `drivers/i2c/busses/i2c-k1.c`（Linux）/ `drivers/i2c/k1_i2c.c`（U-Boot） | I2C 控制器时序；**U-Boot 版最简单，优先抄它** |

### 4.2 pinctrl 字段（K3）

```text
bit[2:0]   mux
bit[8]     schmitt (K3)
bit[12:9]  drive strength (K3，4 bit)
bit[13]    pulldown
bit[14]    pullup
bit[15]    pull enable
```

IO 电源域是**受保护**的：访问前必须写 APBC `ASFAR(0x50)=0xBABA`、
`ASSAR(0x54)=0xEB10` 解锁，且**只允许随后的一次访问**。

### 4.3 I2C 控制器

- 目前内核是**轮询**实现，没有用中断（AIA 外部中断还是 TODO）；
  做完整驱动时建议放到 `driver/i2c/`，平台只提供时钟/复位/pinctrl 资源；
- 顺序固定：**APBC 时钟 → 复位脉冲 → 控制器内部 reset → 传输**；
- 每次传输前都做一次 `reset()`（U-Boot 就是这么干的），比“复用上一次状态”稳；
- 中断模式需要接 APLIC/IMSIC，在那之前轮询版足够初始化外设。

### 4.4 通用排查方法

1. **先在 vendor Linux / U-Boot 里拿“标准答案”**：
   `busybox devmem 0x...` / U-Boot `md.l 0x...`，把能工作的寄存器值记下来；
2. **内核里 dump 同样的寄存器**，逐字对比（ICR/ISR/IBMR、时钟、pad）；
3. 任何“写成功但没效果”的 MMIO，先怀疑**时钟/复位/总线状态**，
   再加 **readback** 验证；
4. W1C 状态位按“等置位 → 写 1 清 → 等下一个事件”处理；
5. **时好时坏先彻底断电**。

---

## 5. 验证

- 启动日志：`[fan] CTF2301 @ I2C6: manual PWM=16 (quiet)`；
- 读回 `CONFIG_FAN=0x20`、`PWM_VALUE=0x10`；
- 风扇从开机起就是低速（不再需要 U-Boot 里手动 `i2c mw`）；
- 彻底断电冷启动、以及内核 `reboot` 后（内核每次启动都会重新初始化）都生效。
