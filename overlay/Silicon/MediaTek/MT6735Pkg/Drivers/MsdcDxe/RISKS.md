# 风险清单：需要在 V168 真机上核对的事项（按风险从高到低）

每条给出：不确定的是什么、依据、**怎么核对**。MsdcImplLib 的构造函数（`MsdcLogClockTree()`）会在 MsdcDxe 加载时用 `DEBUG_INFO` 打印三个 PLL 的 CON0/CON1 与频率、`CLK_CFG_2/3`、`PERI_PDN0_STA`、`GPIO_MODE17/18/19`，下面多处用到这份日志。

---

## 1. PIO 写路径（上游 bug 的修复 + 128 字节 FIFO 假设）—— 高

- **不确定**：`MsdcFifoTxBytes()` 的修复（`>> 16`）是按寄存器定义推出来的，没有真机验证；整个 PIO 写/读路径还依赖 "MSDC FIFO = 128 字节"（来源只有 U-Boot 端口的 `#define MSDC_FIFO_SIZE 128`，主线用 DMA 不走 PIO）和 `MSDC_FIFOCS.RXCNT/TXCNT` 的位置。往 ESP 写文件（Shell `cp`/`echo`、安装/更新引导项）都会经过 `EmmcWriteBlocks` → `MsdcPioWrite`；如果 UEFI 变量后端落在 eMMC 上，变量保存也会经过它。
- **怎么核对**：
  1. 先只读：启动到 UEFI Shell，用 eMMC 上的一个分区做大量读取（例如 `comp` 比较两个相同内容的读取，或在 Linux 下 `md5sum` 分区，再在 UEFI 下读出比较）。读路径与写路径共用 FIFO 计数逻辑，先确认读正确。
  2. 再写：在 Linux 下备份一个可丢弃分区（例如 cache 分区），在 UEFI 下用 Shell 往它写一个已知模式（`echo` 大文件 / `cp`），回 Linux 用 `cmp`/`md5sum` 逐字节比对。重点观察 `MsdcDxe: Data not fully wrote!`、`DATCRCERR`、`DATTMO` 是否出现。
  3. 若出现 CRC 错误，优先怀疑 FIFO 深度：把 `MSDC_FIFO_SIZE` 改小（64）再试；仍失败则改用 DMA（主线/U-Boot 都用 DMA，需要 GPD/BD 描述符）。
- **缓解**：修复只影响写；读不受影响。

## 2. LK 留下的 PLL / mux 实际值与 preloader 黄金值不同 —— 高

- **不确定**：FACTS.md §4 的 PLL 值来自 SoCXin/MT6737 仓库的 MT6735 preloader，V168 的 preloader/LK 版本可能不同（例如把 MSDCPLL 设成别的频率，或 HS400 路径把 MSDC0 的 mux 改成 1）。MsdcImplLib 不假设频率，而是读 `CLK_CFG_3` + PLL 寄存器算出来，但**所用的 postdiv 位置（CON0[6:4]）依赖厂商模型**；如果真机上 CON0[6:4] 与 CON1[26:24] 不一致而硬件实际用后者，算出的源频率会错 2 倍，导致卡时钟比预期快一倍（可能出 CRC 错误）。
- **怎么核对**：
  1. 看构造函数日志：期望 `msdcpll = 800.812 MHz (CON0=0x111 CON1=0x810f6276)`、`mainpll = 1092.000 MHz (CON0=0xf1000101 CON1=0x800a8000)`、`univpll = 1248.000 MHz (CON0=0xff000011 CON1=0x81180000)`。三个都吻合 → 风险消除。
  2. 任一不吻合：把 CON0/CON1 记下来，用 FACTS.md §5 的公式手算；如果 CON0[6:4] 与 CON1[26:24] 给出的分频不同，用读出的实际卡时钟判断哪个对：在 UEFI Shell 里对一个 ~50 MB 文件计时，1 位总线 33 MHz 应约 3–4 MB/s，若接近 7–8 MB/s 说明源频率被低估了一半（真实频率是算出来的 2 倍），此时应改用 CON1[26:24]。
  3. `CLK_CFG_3` 期望 `0x07020202`（MSDC0 sel 2 / MSDC1 sel 2），或 MSDC0 为 sel 1。
- **缓解**：eMMC 在 LK 之后一直以该源时钟工作，读出的 mux 值一定可用；风险只在"算出来的频率"上。

## 3. MT6735 pinctrl 模式寄存器布局（3 bit / 10 脚 / RMW）—— 高

- **不确定**：布局来自主线和 U-Boot 两个独立驱动（两处在引脚 182–184 上互相矛盾，已按主线取均匀步长），没有寄存器手册；pinctrl 基址 0x10211000 需要 V168 的页表把它映射成设备内存（lead 已确认内存表里有 `Pinctrl`）。
- **怎么核对**：
  1. `InitGpio(1)` 之后读回 `0x10211400`/`0x10211410`：期望 bit [18:16]、[21:19]、[24:22]、[27:25]（GPIO166–169）和 `0x10211410` 的 bit [2:0]、[5:3]（GPIO170–171）都为 `001`。构造函数日志里的 `GPIO_MODE17/18` 是 InitGpio **之前**的值，可用来对照 LK 原来的设置。
  2. 插卡后看 `MsdcDxe: Found SD device at controller with index 1`。若 CMD8/ACMD41 全部超时而模式位已正确，转第 4 条。
  3. 不要用上游 `GpioDxe` 的 `SetMode()` 做对照（它在 MT6735 上写错地址，FACTS.md §7.2）。

## 4. MSDC1 引脚的默认电气状态（上拉 / 输入使能）—— 中高

- **不确定**：`InitGpio()` 只设复用模式，不碰 IES（输入使能）、上下拉和驱动强度，这与主线 `mmc1_pins_default`（只设 `pinmux` 和 `drive-strength = <2>`）以及上游 MT6789 实现一致。主线在 V168 上不额外配置上拉也能工作，说明 LK 留下的默认状态可用；但那是"主线在 LK 之后"的默认状态，UEFI 与之处在同一阶段，理论上相同。LK 自己初始化 MSDC1 时会显式做两步（`[LK]` msdc.c `msdc_host_power()` → `msdc_config_pin(host, MSDC_PIN_PULL_UP)` 和 `msdc_set_ies()`）：
  - 上下拉：`0x10211C80`（`MSDC1_GPIO_PUPD0_G4_ADDR = GPIO_REG_BASE 0x10211000 + 0xC80`）的 bit [23:0] 写 `0x222262`（LK 注释 "cmd/dat: pu-50k, clk: pd-50k"；每脚 4 位、共 6 个脚，其中 nibble [11:8] = 6 对应 CLK 下拉，其余 5 个 nibble = 2 对应 CMD/DAT 上拉）；
  - 输入使能：`0x10211C00`（`MSDC1_GPIO_IES_G4_ADDR`）的 bit [4:2] 写 `111`。
  LK 的顺序是 **引脚上拉 → 主机电源 → 时钟**。
- **怎么核对**：若第 3 条的模式位正确但卡仍无响应（CMD8/ACMD41 超时，或 `MSDC_PS` 读回 CMD/DAT 全 0），在 Linux 下 `cat /sys/devices/virtual/misc/mtgpio/pin`（厂商内核）或 `/sys/kernel/debug/pinctrl` 读 GPIO166–171 的 IES/PULL 状态，与 UEFI 阶段对照；必要时在 `InitGpio(1)` 里按上面的 LK 值补写这两个寄存器（它们都在 `Pinctrl` 0x10211000 + 0x1000 的映射范围内）。
- **附带**：V168 的卡检测脚 GPIO5 不可用（FACTS.md §6.3），UEFI 每次启动都会对空卡槽做一次带超时的探测，属于预期行为。

## 5. eMMC 在 LK 之后的模式与 1.8 V VCCQ —— 中

- **不确定**：LK 可能把 eMMC 留在 HS400 / 8 位 / 1.8 V 信令状态，控制器的 EMMC50_CFG* 寄存器也保留 LK 的值；上游 `MsdcInit()` 只做 `MSDC_CFG_RST` 软复位并重写 CKMOD/CKDIV/PATCH/IOCON/PAD_TUNE0，不复位 EMMC50_CFG0 以外的寄存器。主线 `msdc_init_hw()` 也不清它们，并且主线是在 LK 之后直接初始化 eMMC 的（同样的起点），所以大概率没问题。另外 V168 的 eMMC VCCQ 固定为 1.8 V（VIO18），而上游 `EMMCSendOpCond()` 的电压窗口参数为 0，不做 1.8 V 协商——主线同样不协商却能工作。
- **怎么核对**：看日志 `EMMCSendOpCond failed`/`CardAllSendCid failed`/`EMMCSwitch failed`；成功后用 Shell 读一个分区与 Linux 下的 md5 比对（读正确即说明 CMD1→CMD2→CMD3→CMD7→CMD6(HS)→CMD13 链路和 1.8 V 信令都正常）。

## 6. MT6328 稳压器的协议名字与 V168 的供电极性 —— 中

- **不确定**：(a) 并行任务实现的 PMIC 驱动是否使用 `ldo_vmc` / `ldo_vmch` / `ldo_vemc` 这三个名字（主线名是 `ldo_vemc_3v3`，U-Boot 名是 `ldo_vemc3v3`）；名字不对时 `PowerControl()` 只打印错误并继续，TF 卡会因为没电而探测失败（eMMC 不受影响）。(b) V168 上 VMCH = 卡 VDD、VMC = I/O 轨（DTS 注释，与参考板相反）；UEFI 下两者都设 3.3 V，极性反了也不影响 3.3 V 工作。
- **怎么核对**：日志里不应出现 `MsdcImplLib: ldo_vmch ... failed`；插入 TF 卡后应能识别。若失败，先用 `RegulatorIsEnabled()` 的返回值或万用表量卡槽 VDD 引脚确认供电。

## 7. `async_fifo`：主线 false / U-Boot true —— 中

- **不确定**：两个真机验证过的参考在 `MSDC_PATCH_BIT2` 的处理上相反（FACTS.md §8.3）。MsdcImplLib 按主线取 `FALSE`（PB2 保持复位值，只多置 SUPPORT_64G）。U-Boot 取 `TRUE` 会清 CFGRESP、清 CFGCRCSTS、置 RESPWAIT=3。
- **怎么核对**：若 eMMC 或 SD 在高速（50 MHz 请求）下出现 CMD CRC 错误或数据 CRC 错误而 400 kHz 识别阶段正常，把 `gPlatformInfo.AsyncFifo` 改为 `TRUE` 重试；两者必有一个适合，主线值是首选因为它是 V168 上实际运行的配置。

## 8. DXE 派发顺序：PMIC 驱动必须先于 MsdcDxe —— 中

- **不确定**：`MsdcDxe.inf` 的 Depex 仍是 `TRUE`（上游），`MsdcImplLib` 对 `gMediaTekPmicProtocol` 是惰性定位（构造函数里找不到也不报错），因此若 `MT6328PmicDxe` 在 `MsdcDxe` 之后派发，TF 卡不会上电。
- **怎么核对**：FDF 中 `MT6328PmicDxe.inf` 的位置在 `MsdcDxe.inf` 之前（上游 stonePkg 的 DXE.inc 就是这样）；日志里 `MsdcImplLib: MT6328 PMIC protocol not found` 不应出现。若项目希望强制顺序，可把 Depex 改为 `gMediaTekPmicProtocolGuid`（代价：没有 PMIC 驱动时连 eMMC 也不会初始化）。

## 9. 实际总线时钟比请求值低、且只有 1 位总线 —— 低（性能）

- **事实**：按 FACTS.md §5，eMMC 实际约 33.4 MHz、SD 约 25 MHz（因为 200.2 MHz 的 `ceil` 取整），都是 1 位总线，约 3 MB/s 和 2.5 MB/s。加载 30 MB 的内核 + initrd 需要 ~10 s。
- **怎么核对 / 改进**：若要提速，可选：(a) MSDC1 的 mux 改为 sel 6（univpll_d26 = 48 MHz，标准 SD 时钟，`ClockControl()` 里改一个常量）→ 48 MHz；(b) 在 `CardSetBusMode()` 里给 eMMC 加 `EMMCSwitch(3, 183, 2, 0)` + `MsdcSetBusWidth(Private, 8)`，给 SD 加 ACMD6 + `MsdcSetBusWidth(Private, 4)`。这两项都没有包含在本次交付里，因为它们超出"必须改"的范围。

## 10. `MSDC_PATCH_BIT2.SUPPORT_64G` 新置位 —— 低

- **不确定**：按主线 `mt6735_compat.support_64g = true` 新置了 BIT1；U-Boot 端口不置该位也能工作。
- **怎么核对**：若加上后 eMMC 识别失败（不应发生），删掉 `MsdcInit()` 里的那一行 `MsdcSetBits (Private, MSDC_PATCH_BIT2, MSDC_PB2_SUPPORT_64G)`。

## 11. 内存表映射 —— 低（lead 已处理）

- **不确定**：MsdcImplLib 直接用 `MmioRead32/MmioWrite32` 访问 `0x10002000`（pericfg）、`0x10210000`（topckgen）、`0x10209000`（apmixedsys）、`0x10211000`（pinctrl），这些地址必须在页表里映射为设备内存。
- **怎么核对**：V168 的 MemoryMapLib 里有 `Pericfg`、`Top Ck Gen`、`AP Mixed`、`Pinctrl`、`MSDC-0`、`MSDC-1`（lead 已确认）；若访问触发异常，先检查这几项是否 `AddDev` + `MMAP_IO`。

## 12. 轮询上限的副作用 —— 低

- **事实**：复制版给所有等待加了上限（时钟稳定/复位 1 s、命令前忙等 5 s、命令响应 5 s、数据传输 30 s，后两者用 TimerLib 计时）。擦除（`EmmcEraseBlocks`，CMD38）后的忙等可能超过 5 s，此时会返回 `EFI_TIMEOUT`；上游会一直等。UEFI 启动过程不做擦除。
- **怎么核对**：若在 Shell 里执行擦除命令得到超时，把 `MSDC_BUSY_MAX_TRIES` 调大。

---

## 附：与 UEFI 无关但值得记录的旁证

- 主线 MT6735 时钟驱动（`clk-mt6735-topckgen.c`）把 `syspll1_d4`、`univpll1_d4` 等建模成 `mainpll/4`、`univpll/4`，与 LK 的频率表和 MT2701 模型不符（FACTS.md §3.1）。这会让主线内核对这些时钟的 `clk_get_rate()` 偏大一倍。V168 DTS 注释里的 "The 400 MHz parent"（指 MSDCPLL_D4）很可能就是这个偏差造成的：按 LK 的值 MSDCPLL_D4 实际是 200 MHz。
- 主线 MT6735 的 `mt6735_compat.async_fifo = false` 与 U-Boot 端口的 `true` 相反（见第 7 条）。
