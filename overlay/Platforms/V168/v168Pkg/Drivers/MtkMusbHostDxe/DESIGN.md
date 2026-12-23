# MUSB 主机驱动（MtkMusbHostDxe）：设计与风险

V168 的 USB 控制器是联发科 MT6735 / MT6737T 的 MUSB（Mentor Inventra）双角色控制器，本机只用它的主机模式。
驱动位置：`overlay/Platforms/V168/v168Pkg/Drivers/MtkMusbHostDxe/`（`MtkMusbHostDxe.c`、`MtkMusbRegs.h`）。
状态：**已编译进固件，没有在真机上验证过。**

## 1. 硬件事实

每条都有来源，缩写同 `MtkMusbRegs.h` 文件头：[MAINLINE] 本机主线内核 `drivers/usb/musb/`（`musb_regs.h`、`musb_core.c`、`musb_host.c`、`mediatek.c`）；[VENDOR] 厂商 3.10 内核 `drivers/misc/mediatek/usb20/`；[PHY] 主线 `phy-mtk-tphy.c`；[CLK] 主线 `clk-mt6735-pericfg.c`；[DTS] 本机设备树；[LK] 原厂 LK `platform/mt6735`；[PINCTRL] 主线 `pinctrl-mt6735.c`。

| 项 | 值 | 来源 |
| --- | --- | --- |
| 控制器基址 | `0x11200000`，0x1000 字节（内存表 "USB Controller" 映射 64 KiB，覆盖 `0x480` 起的总线控制块） | [DTS] |
| PHY | T-PHY v1，端口 0 在 `0x11210800` | [DTS] [VENDOR] |
| 时钟门控 | pericfg `0x10002000` PDN0 bit 10（使能 = 向 PDN0_CLR `0x10` 写 1） | [CLK] |
| 复位 | pericfg RST0 bit 28（主线）/ bit 29（厂商 OTG 路径） | [CLK] [VENDOR] |
| 寄存器模型 | Mentor 原版 + INDEX 索引：`INDEX`（0x0E）选择端点寄存器组 `0x10–0x1F`；总线控制寄存器在 `0x480 + 8 × ep`（16 位） | [VENDOR] |
| FIFO | 厂商主机模式表：EP1 收 64 / 发 64，EP2–EP7 收发各 512，EP8 收 64 / 发 512；全部单缓冲 | [VENDOR] |
| 端点数 | 8 个（`EPINFO` 寄存器在运行时核对） | [MAINLINE] |
| 数据口 | FIFO 在 `0x20 + 4 × ep`，按 32 / 16 / 8 位访问 | [MAINLINE] |
| VBUS | 5 V 来自 NCP1854 充电芯片的 OTG 升压（I2C1 `0x11008000`，地址 `0x36`，CTRL1 bit 5 OTG_EN = 1、bit 6 CHG_EN = 0）；LK 离开时升压是关的 | [LK] [DTS] 主线 `ncp1854_charger.c` |
| DRVVBUS | GPIO83 功能 2，pinctrl `0x10211380` bit [11:9]（MT6735 的模式寄存器每脚 3 bit） | [DTS] [PINCTRL] |
| ID 脚 | GPIO0，输入 | [DTS] |

## 2. 驱动设计

- **提供 `EFI_USB2_HC_PROTOCOL`**，让上游已有的 `UsbBusDxe`、`UsbKbDxe`、`UsbMassStorageDxe` 正常工作。单根端口；支持高速、全速、低速设备。
- **只用轮询，不用中断**：控制器的中断在联发科封装层被屏蔽（`L1INTM = 0`），状态寄存器靠轮询。所有等待都用 `gBS->Stall()` 计时限。
- **只用 PIO，不用 DMA**：数据经端点 FIFO 收发。
- **传输类型**：控制、批量、中断；等时传输返回 `EFI_UNSUPPORTED`。EP1 承担同步的批量和中断传输；EP2–EP8 分配给异步中断管道（键盘）。
- **主机会话启动顺序**（照 [MAINLINE] `mtk_host_enable_work`）：解除 PHY 的空闲 → PHY 切主机 → 置 SESSION → 等 VBUS 有效 → 启动控制器核心 → 再置 SESSION。VBUS 由 `Ncp1854EnableOtg(TRUE)` 打开升压，DRVVBUS 引脚同时切到功能 2。
- **根集线器仿真**：没有真实的集线器寄存器，连接 / 断开由轮询 `DEVCTL` 的设备位得出，端口状态按 UEFI 规范的位定义报告。
- **退出**：注册 ExitBootServices 回调，关掉 OTG 升压和会话，避免把 5 V 留给内核处理。

## 3. 风险清单（按风险从高到低）

| # | 风险 | 怎么核对 |
| --- | --- | --- |
| 1 | **VBUS 不上电**：升压需要 I2C1 上两步写 NCP1854；任何一步失败，总线供电的键盘和 U 盘都不会工作。I2C1 的 13.65 MHz 模块时钟是推断值。 | 看 UEFI 日志里的 `MtkMusb: NCP1854 OTG boost ... failed`；用万用表量 OTG 口的 VBUS；插自供电设备（有源集线器）看能否枚举 |
| 2 | **主机会话起不来**：ATF / LK 留下的控制器、PHY 状态未知；LK 在退出时把 OTG 关了。 | 看日志里的 `MtkMusb: ready (... hwvers ..., id pad ...)` 和会话启动的错误码；对照 LK 的 `usb20.c` 初始化序列 |
| 3 | **PHY 寄存器值**：来自主线 T-PHY v1 驱动和厂商代码，但本机 LK 可能写入了不同的值。 | 在 Linux 下读 `/sys/kernel/debug/regmap/11210000.usbphy/registers`（若可用）与驱动写入值对比 |
| 4 | **角色与 ID 脚**：本机在 Linux 下工作在设备模式（USB 网络）；UEFI 强制主机模式。ID 脚电平与角色的关系按 [DTS] 推断。 | 看日志里的 `id pad` 值；不插 OTG 线时 UEFI 不应报连接 |
| 5 | **PIO 吞吐**：大文件读取慢（U 盘安装介质可能只有几 MB/s）。功能正确性优先，速度后续再看。 | 在 UEFI Shell 里读一个大文件计时 |
| 6 | **FIFO 表是厂商主机模式的**，高速批量传输的单缓冲 512 字节可能不够。 | 高速 U 盘枚举后连续读 10 MB 校验 md5 |

## 4. 没有做的

- DMA 传输。
- 等时传输（摄像头、音频）。
- USB 角色切换（UEFI 里固定主机）。
- 过流保护：MT6735 没有过流检测输入，`USB_PORT_STAT_C_OVERCURRENT` 永远不上报。
