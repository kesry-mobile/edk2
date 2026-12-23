# 上游 MsdcDxe 的改动说明（V168 / MT6735）

对应交付物：`sub/msdc/MsdcDxe/`（`MsdcDxe.c`、`MsdcDxe.h`、`MsdcUtils.c`、`MsdcDxe.inf`）是上游
`Silicon/MediaTek/MediaTekPkg/Drivers/MsdcDxe/` 的复制件。`MsdcUtils.c` 与上游逐字节相同；`MsdcDxe.c` 的每一处改动都带 `V168:` 注释；用 `diff -u` 对比上游可得到 18 个 hunk，下面逐条说明。建议放到 `overlay/Silicon/MediaTek/MT6735Pkg/Drivers/MsdcDxe/`（目录名随项目约定），FDF 里用这一份替换上游的 `MediaTekPkg/Drivers/MsdcDxe/MsdcDxe.inf`。

---

## 1. 必须改（与 SoC 无关的上游 bug）

### 1.1 PIO 写路径 FIFO 计数未右移 —— 写操作会冲掉 FIFO 数据

`MsdcDxe.c` `MsdcFifoTxBytes()`：

```c
// 原
*TxBytes = FifoCs & (0xff << 16);
// 改
*TxBytes = (FifoCs >> 16) & 0xff;
```

理由：`MSDC_FIFOCS.TXCNT` 在 bit [23:16]（主线 mtk-sd.c `MSDC_FIFOCS_TXCNT GENMASK(23, 16)`，U-Boot `MSDC_FIFOCS_TXCNT_S 16`）。上游返回的是没有右移的值（1 字节 → 0x10000），于是 `MsdcPioWrite()` 里的 `if (MSDC_FIFO_SIZE - TxBytes >= ChunkSize)`（128 − 65536）在 UINT32 下回绕成巨大正数，判断永远为真：驱动在每个循环都往 FIFO 塞满 128 字节而不管 FIFO 是否已满，512 字节的块写到第二块时 FIFO 已满，数据被丢弃/覆盖 → 卡端 CRC 错误或静默写坏。读路径（`MsdcFifoRxBytes`）没有这个问题。**这个 bug 影响所有用该驱动写卡的平台**（变量保存、往 ESP 写文件都会经过 `EmmcWriteBlocks` → `MsdcPioWrite`）。

### 1.2 所有轮询循环加上限 —— 控制器无响应时不再挂死整个固件

上游有 7 处无限循环：`MsdcReset()`、`MsdcClearFifo()`、`MsdcSetMclk()` 等 CKSTB、`MsdcPollInterrupts()`、`MsdcPioRead()`、`MsdcPioWrite()`、`MsdcSendCmd()` 等 SDCBUSY。正常情况下控制器会 raise CMDTMO/DATTMO 让循环退出；但如果 MSDC1 的时钟/电源没起来（寄存器读到全 0），`MsdcPollInterrupts()` 永远不退出，UEFI 在启动阶段就卡死。主线对应处全部是 `readl_poll_timeout()`。

```c
// 新增常量（带 100 us 延时的循环保留上游的周期，用次数计上限；
// 紧凑的中断轮询循环用 TimerLib 的墙上时间计上限）
#define MSDC_POLL_DELAY_US       100
#define MSDC_HW_POLL_MAX_TRIES   10000      // 1 s：复位 / 清 FIFO / 时钟稳定
#define MSDC_BUSY_MAX_TRIES      50000      // 5 s：命令前等卡不忙（R1b/擦除可达数秒）
#define MSDC_CMD_TIMEOUT_US      5000000    // 5 s：等命令响应中断
#define MSDC_DATA_TIMEOUT_US     30000000   // 30 s：等数据传输中断（400 kHz 下读 64 KiB 约 1.3 s）

// 新增辅助函数
STATIC BOOLEAN MsdcTimedOut (IN UINT64 Start, IN UINT32 TimeoutUs)
{
  return GetTimeInNanoSecond (GetPerformanceCounter () - Start) >= (UINT64)TimeoutUs * 1000;
}

// MsdcReset / MsdcClearFifo：原
} while (Reg & MSDC_CFG_RST);
// 改
} while ((Reg & MSDC_CFG_RST) && --Tries != 0);

// MsdcPollInterrupts：原
while (TRUE) {
  MsdcRead (Private, MSDC_INT, &IntStatus);
  if (IntStatus & (ExpectedInterrupts)) break;
}
// 改（无延时，与上游一致）
UINT64 Start = GetPerformanceCounter (); // V168
while (TRUE) {
  MsdcRead (Private, MSDC_INT, &IntStatus);
  if (IntStatus & (ExpectedInterrupts)) break;
  if (MsdcTimedOut (Start, MSDC_CMD_TIMEOUT_US)) { DEBUG (...); return EFI_TIMEOUT; }
}

// MsdcSendCmd 的忙等待：原
do { MsdcCheckBusy (Private, &IsBusy); MicroSecondDelay (100); } while (IsBusy);
// 改
IsBusy = TRUE;
do { MsdcCheckBusy (Private, &IsBusy); if (!IsBusy) break; MicroSecondDelay (100); } while (--Tries != 0);
if (IsBusy) { DEBUG (...); return EFI_TIMEOUT; }

// MsdcPioRead / MsdcPioWrite：循环体开头加（同样无延时）
if (MsdcTimedOut (Start, MSDC_DATA_TIMEOUT_US)) return EFI_TIMEOUT;
```

 MsdcReset/MsdcClearFifo 是 VOID 函数，超时后只是停止等待（此时控制器已不可用，后续命令会以 EFI_TIMEOUT 失败并跳过该主机）。

### 1.3 `InitMsdc()`：`UseTop = FALSE` 时不再要求 "MSDC Top-%u" 内存区域

```c
// 原
ZeroMem(MsdcName, sizeof(MsdcName));
AsciiSPrint(MsdcName, sizeof(MsdcName), "MSDC Top-%u", i);
Status = LocateMemoryRegionByName (MsdcName, &Region);
if (EFI_ERROR (Status)) { ...; continue; }
Private->TopMmioReg = Region.Address;
// 改
if (gPlatformInfo.UseTop) {
  ZeroMem(MsdcName, sizeof(MsdcName));
  AsciiSPrint(MsdcName, sizeof(MsdcName), "MSDC Top-%u", i);
  Status = LocateMemoryRegionByName (MsdcName, &Region);
  if (EFI_ERROR (Status)) { ...; continue; }
  Private->TopMmioReg = Region.Address;
}
```

理由：MT6735 没有 MSDC Top 寄存器块（见 FACTS.md §1），`UseTop = FALSE` 时 `TopMmioReg` 从不被访问，但上游仍要求该区域存在并在此处 `continue` 跳过主机（只打一行 `EFI_D_ERROR`）。改后 lead 侧的 "MSDC Top-0/1" 占位区域变成可选（保留也不会出错）。

---

## 2. 应当改（协议语义 / 明显笔误）

### 2.1 `MsdcPassThru()`：异步调用时要触发 Event

```c
// 原
return MsdcSendCmd(Private, Packet);
// 改
Status = MsdcSendCmd(Private, Packet);
if ((Event != NULL) && !EFI_ERROR (Status)) {
  gBS->SignalEvent (Event);
}
return Status;
```

理由：UEFI 规范要求 `PassThru()` 在 `Event != NULL` 时于命令完成后触发该事件。上游忽略 `Event`；`EmmcDxe`/`SdDxe` 的异步路径（`EmmcRwMultiBlocks`/`SdRwMultiBlocks` 带 Token 事件）会在返回后等待该事件，没有这一行就会永久等待。同步路径（FAT、Shell、启动加载器）不受影响。

### 2.2 `MsdcGetSlotNumber()`：长度判断的逻辑笔误

```c
// 原（两个 != 用 || 连接，只有两者长度恰好相等时才碰巧成立）
(DevicePathNodeLength (DevicePath) != sizeof (SD_DEVICE_PATH)) ||
(DevicePathNodeLength (DevicePath) != sizeof (EMMC_DEVICE_PATH))
// 改
(DevicePathNodeLength (DevicePath) != sizeof (EMMC_DEVICE_PATH))
```

理由：`SD_DEVICE_PATH` 和 `EMMC_DEVICE_PATH` 都是 6 字节（Header + 1 字节 SlotNumber），语义上只需判断节点长度等于这个结构体大小。行为不变，去掉误导性的写法。

---

## 3. MT6735 相关

### 3.1 `MSDC_PATCH_BIT2` 置 `SUPPORT_64G`（`MsdcDxe.h` 新增宏）

```c
// MsdcDxe.h 新增
#define MSDC_PB2_SUPPORT_64G    (BIT1)
// MsdcInit() 在写 PATCH_BIT1 之后新增
MsdcSetBits (Private, MSDC_PATCH_BIT2, MSDC_PB2_SUPPORT_64G);
```

理由：主线 `msdc_init_hw()` 对 `support_64g = true` 的兼容表置该位，`mt6735_compat.support_64g = true`（FACTS.md §8.3）。上游 `MSDC_PLATFORM_INFO` 没有对应字段，而这份复制件只服务 MT6735，所以直接置位而不扩展头文件。U-Boot 端口不置该位，因此在"不确定"清单里属于最低风险。

### 3.2 `MSDC_PATCH_BIT0 = 0x403c0446` / `MSDC_PATCH_BIT1 = 0xffff4089` —— 不改，加注释说明依据

这两个值对 MT6735 **适用**，复制件保持上游数值，只在 `MsdcInit()` 加了注释（详见 FACTS.md §8）：

- `0x403c0446` 与主线 `msdc_init_hw()` 为 mt6735_compat 组合出的值逐位相同（`ODDSUPP | DIS_WRMON | DESCUP_SEL | CKGEN_MSDC_DLY_SEL=1 | BUSYDLY=15 | DECRCTMO`），主线在 V168 真机上运行；U-Boot 的 MT6735 端口写 `0x403c0046`，仅 `CKGEN_MSDC_DLY_SEL` 为 0，也经过真机验证。
- `0xffff4089` 与 U-Boot MT6735 端口写的值逐位相同；主线算出的是 `0xFE4089`（或含 `SINGLE_BURST` 的 `0xFF4089`），差别仅在上游多置了 `MSDC_CLK_ENFEAT[31:24] = 0xFF`（和 bit 16）。`BIT7 = BUSY_CHECK_SEL = 1` 正是 `busy_check = false` 所要求的。

### 3.3 其余 MT6735 差异全部由 `MsdcImplLib` 吸收，不需要改 MsdcDxe.c

- `MSDC_PAD_TUNE0 = 0xf0`：通过 `gPlatformInfo.MsdcPadTuneReg`。
- 12 位分频 / CKMOD 位段：上游掩码本来就匹配 `clk_div_bits = 12`。
- 时钟、电源、引脚：5 个库函数。

---

## 4. 复制一份 vs 给 `MSDC_PLATFORM_INFO` 加字段

| 方案 | 做法 | 代价 |
|---|---|---|
| **A. 复制 MsdcDxe 到 V168 overlay（推荐，已交付）** | `overlay/.../MsdcDxe/` 4 个文件，INF 换新 FILE_GUID（`5F8FC136-3157-4B70-93FB-9D4E6BCA81A9`），FDF 改引用；`MsdcImplLib.h` 不动 | (1) 与上游分叉：上游以后修 bug 需要手动 `diff` 合并（改动都带 `V168:` 标记，合并成本低）；(2) 不能把 §1 的修复贡献回上游而不另开 PR——建议同时给上游提 PR 修 §1.1/§1.2，合并后 overlay 可以缩小到只剩 §3.1。 |
| B. 只给 `MSDC_PLATFORM_INFO` 加字段，继续用上游 MsdcDxe.c | 需要在 overlay 里覆盖 `Include/Library/MsdcImplLib.h`（加 `Support64G`、`SkipTopRegion` 之类字段）并修改上游 `MsdcDxe.c` 读取新字段 | (1) 仍然要改 `MsdcDxe.c`（否则字段无人读取），所以并没有避免复制；(2) §1.1 的 FIFO bug 和 §1.2 的无限循环与平台信息无关，加字段解决不了；(3) 改共享头文件会让 MT6789/MT6768 的实现也要补字段。 |

结论：§1 的两处 bug 是平台无关的上游缺陷，无论如何都要改 `MsdcDxe.c`，所以采用方案 A；`MSDC_PLATFORM_INFO` 保持上游原样，MT6735 的差异通过已有的 `UseTop`/`MsdcPadTuneReg`/`AsyncFifo`/`BusyCheck`/`StopClkFix`/`EnhanceRx` 字段表达。

---

## 5. `EmmcDxe` / `SdDxe`（mu_basecore release/202608）与本驱动的匹配情况

核对了 `MdeModulePkg/Bus/Sd/EmmcDxe/{EmmcDxe.c,EmmcBlockIo.c}` 和 `SdDxe/{SdDxe.c,SdBlockIo.c}`（本地副本 `temp/edk2-research/mu-basecore/`）：

1. **PassThru 同步语义匹配**：两个消费者在识别阶段全部用 `Event = NULL`（`EmmcGetCsd`/`EmmcGetCid`/`EmmcGetExtCsd`/`EmmcSendStatus`/`EmmcSelect`/`SdGetCsd`/`SdGetCid`/`SdSetRca`/`SdSelect`/`SdSendStatus`），命令类型/响应类型都在上游 `MsdcSendCmd()` 的支持范围内（Bc/Bcr/Ac/Adtc，R1/R1b/R2/R3/R6/R7）。
2. **异步语义不匹配（复制件已修）**：`EmmcReadWrite`/`EmmcReadWriteEx`、`EmmcSetExtCsd`、`EmmcSetBlkCount`、`SdRwSingleBlk`/`SdRwMultiBlk` 在 Token 带 Event 时把 Event 传给 `PassThru()` 并在回调里释放请求；上游不触发 Event → 异步 I/O 永久等待。见 §2.1。
3. **`ResetDevice()` 返回 `EFI_UNSUPPORTED`**：`EmmcResetEx()`/`SdResetEx()` 会把错误返回给 `EFI_BLOCK_IO2_PROTOCOL.Reset()` 的调用者。FAT 和普通启动不调用它；未改（上游行为）。
4. **`GetSlotNumber()` 的 R0 响应**：`SdDxe.c` `DiscoverUserArea()` 先 `SdSelect(Device, 0)`（CMD7 参数 0 = 取消选择，无响应），但 `SdBlockIo.c` `SdSelect()` 在 `Rca == 0` 时不设置 `ResponseType`，而枚举里 `SdMmcResponseTypeR1 == 0`，于是驱动按 R1 发送并等到 CMDTMO。`EmmcDxe` 的 `EmmcSelect(Device, 0)` 同理。两个消费者都忽略这次返回值，之后重新 `SdSetRca`/`EmmcSelect(Rca)`，所以不影响功能，只多一次命令超时。这是 EDK2 消费者自己的历史行为，与所有 PassThru 实现相同，未改。
5. **R2 响应格式匹配**：消费者用 `CopyMem(((UINT8 *)Csd) + 1, &Resp0, sizeof (CSD) - 1)`，驱动按 SDHCI 风格提供 `[127:8]`，一致。
6. **总线宽度**：两个消费者都不切换总线宽度（协议里没有 set_ios），上游驱动也只在初始化时设为 1 位。因此 eMMC 和 SD 都以 **1 位总线**工作（eMMC 约 3.3 MB/s，SD 约 2.5 MB/s，按 FACTS.md §5 的实际时钟）。功能正确但慢；若要提速，需要在 `CardSetBusMode()` 里对 eMMC 追加 `EMMCSwitch(3, 183, 2, 0)`（BUS_WIDTH = 8）+ `MsdcSetBusWidth(Private, 8)`，对 SD 追加 ACMD6 + `MsdcSetBusWidth(Private, 4)`。本次未做（超出"必须改"范围）。
7. **`IoAlign = 4`**：消费者的 CSD/CID/EXT_CSD 缓冲区来自 `AllocateZeroPool`（≥8 字节对齐）或栈，满足驱动的 4 字节对齐假设（`MsdcFifoRead/Write` 里也有逐字节对齐处理）。
8. **`EMMC_SEND_EXT_CSD`（CMD8，512 字节读）**：消费者用 `CommandType = Adtc`、`InTransferLength = 512`，驱动按单块读处理，匹配。消费者不会发 CMD6（SD SWITCH）或 ACMD6，驱动自身在 `CardSetBusMode()` 里发的 `SD_SWITCH_FUNC`（64 字节）走的是驱动内部路径。

---

## 6. 平台集成清单（V168 DSC / FDF / MemoryMapLib）

1. **DSC**：`[LibraryClasses]` 里加 `MsdcImplLib|overlay/Silicon/MediaTek/MT6735Pkg/Library/MsdcImplLib/MsdcImplLib.inf`（覆盖 `MediaTekPkg.dsc.inc` 的 `MsdcImplLib|MediaTekNullPkg/.../MsdcImplNullLib.inf`）。
2. **FDF**：用 overlay 的 `MsdcDxe.inf` 替换 `MediaTekPkg/Drivers/MsdcDxe/MsdcDxe.inf`；顺序上保持 `PmicWrapperDxe` → `MT6328PmicDxe` 在 `MsdcDxe` 之前（上游 stonePkg DXE.inc 就是这样排的）。`MsdcImplLib` 对 PMIC 协议是惰性定位，顺序错了只影响 TF 卡供电，不影响 eMMC。
3. **MemoryMapLib**（lead 已确认会加）：`AddDev` 区域 `Pericfg 0x10002000`、`Top Ck Gen 0x10210000`、`AP Mixed 0x10209000`、`Pinctrl 0x10211000`、`MSDC-0 0x11230000`、`MSDC-1 0x11240000`；`MSDC Top-0/1` 占位现在可选。
4. **上游 GpioDxe**：不要在 MT6735 上依赖它的 `SetMode()`（FACTS.md §7.2）；MsdcDxe 已不依赖它。
