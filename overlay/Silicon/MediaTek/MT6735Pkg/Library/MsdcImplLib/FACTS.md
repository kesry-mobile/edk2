# MT6735 MSDC 寄存器与时钟事实（V168 / MT6735T / MT6328）

约定：
- 「事实」= 直接来自源码/设备树的寄存器定义；「推断」= 由多处证据推出、尚未在 V168 真机上读回核对。
- 路径缩写：
  - `[DTS]` = `kernel/arch/arm64/boot/dts/mediatek/mt6735.dtsi`、`mt6735-v168-min.dts`、`mt6328.dtsi`（本机主线树）
  - `[SD]` = `kernel/drivers/mmc/host/mtk-sd.c`（主线，寄存器偏移与 `mt6735_compat`；本机主线没有单独的 mtk-sd.h，偏移都定义在 mtk-sd.c 第 53–90 行）
  - `[PINCTL]` = `kernel/drivers/pinctrl/mediatek/pinctrl-mt6735.c`、`pinctrl-mtk-common-v2.c`、`include/dt-bindings/pinctrl/mediatek,mt6735-pinctrl.h`
  - `[CLK-P]` `[CLK-T]` `[CLK-A]` = `kernel/drivers/clk/mediatek/clk-mt6735-pericfg.c` / `-topckgen.c` / `-apmixedsys.c`；`[CLK-G]` = 同目录 `clk-gate.c`、`clk-mux.c`、`clk-pll.c`
  - `[UBOOT]` = LumiPlayground/u-boot 分支 `v2025.07-mt6735` 的 `drivers/mmc/mtk-sd.c`、`drivers/clk/mediatek/clk-mt6735.c`、`drivers/pinctrl/mediatek/pinctrl-mt6735.c`（本地副本：`temp/edk2-research/uboot-mt6735/`）
  - `[VCLK]` = 联发科厂商内核 `drivers/clk/mediatek/clk-mt6735.c`、`clk-mt6735-pll.c`（本地副本：`temp/edk2-research/vendor-mt6735/`）
  - `[PREL]` = MT6735 preloader `platform/mt6735/src/drivers/pll.c`（SoCXin/MT6737 仓库，本地副本 `temp/edk2-research/lk-mt6735/preloader-pll.c`）
  - `[LK]` = MT6735 LK `platform/mt6735/msdc.c`、`include/platform/msdc.h`（本地副本同上目录）
  - `[EDK2]` = 上游树 `Silicon/MediaTek/MediaTekPkg/Drivers/MsdcDxe/`、`Include/Library/MsdcImplLib.h`

---

## 1. 控制器与寄存器块

| 项目 | 值 | 来源 |
|---|---|---|
| MSDC0 基址 / 中断 | `0x11230000` / `GIC_SPI 79` | `[DTS]` mt6735.dtsi `mmc0: mmc@11230000` |
| MSDC1 基址 / 中断 | `0x11240000` / `GIC_SPI 80` | `[DTS]` mt6735.dtsi `mmc1: mmc@11240000` |
| MSDC Top 寄存器块 | **不存在**（节点只有一个 `reg`；主线 `mt6735_compat` 没有 `.needs_top_base`） | `[DTS]`、`[SD]` mt6735_compat |
| `MSDC_PAD_TUNE0` 偏移 | `0xf0`（`MSDC_PAD_TUNE` = `0xec`、`MSDC_PAD_TUNE1` = `0xf4`） | `[SD]` `#define MSDC_PAD_TUNE0 0xf0`；`[UBOOT]` `struct mtk_sd_regs`（pad_ctrl2 0xe8 → pad_tune 0xec → pad_tune0 0xf0） |
| `MSDC_PATCH_BIT0/1/2` | `0xb0 / 0xb4 / 0xb8` | `[SD]`、`[EDK2]` MsdcDxe.h |
| `EMMC50_CFG0` | `0x208`（`CFCSTS_SEL = BIT4`） | `[SD]`、`[UBOOT]`（emmc50_cfg0 = 0x204 + 30×4） |
| `SDC_FIFO_CFG` | `0x228` | `[SD]`、`[EDK2]` |
| `MSDC_CFG` 字段（MT6735 用 12 位分频） | `CKMOD = [21:20]`，`CKDIV = [19:8]`，`HS400_CK_MODE_EXTRA = BIT22`，`CKSTB = BIT7`，`CKPDN = BIT1`，`MODE = BIT0`，`RST = BIT2`，`PIO = BIT3` | `[SD]` `MSDC_CFG_CKMOD_EXTRA GENMASK(21,20)`、`MSDC_CFG_CKDIV_EXTRA GENMASK(19,8)`；`mt6735_compat.clk_div_bits = 12` → `msdc_set_mclk()` 走 `clk_div_bits != 8` 分支写 `(mode << 12) \| div` |
| `CKPDN` 极性 | 1 = 时钟输出开启（"clock free running"），0 = 停止 | `[SD]` `msdc_init_hw()` `sdr_set_bits(MSDC_CFG, MODE \| CKPDN)`；`msdc_set_mclk()` 改分频前 `clr_bits(CKPDN)`、改完 `set_bits(CKPDN)`；`hz == 0` 时 `clr_bits(CKPDN)` |
| `SDC_CFG` 字段 | `BUSWIDTH = [17:16]`，`SDIO = BIT19`，`SDIOIDE = BIT20`，`DTOC = [31:24]` | `[SD]` |
| `MSDC_FIFOCS` 字段 | `RXCNT = [7:0]`，`TXCNT = [23:16]`，`CLR = BIT31` | `[SD]`、`[UBOOT]` |
| FIFO 大小 | 128 字节 | `[UBOOT]` `#define MSDC_FIFO_SIZE 128`（真机验证过的 MT6735 端口）；`[EDK2]` 同 |

结论：上游 `MsdcDxe.c` 的 `MsdcSetMclk()` 掩码（`~(3 << 20)`、`~(0xfff << 8)`、`HS400CKMD = BIT22`）、`MsdcSetBusWidth()`、`MsdcSetTimeout()`、`MsdcFifoRxBytes()` 的位置对 MT6735 都是正确的；只有 `MsdcFifoTxBytes()` 有 bug（见 UPSTREAM-CHANGES.md）。

---

## 2. 时钟门控（pericfg）

事实：
- pericfg 基址 `0x10002000`（`[DTS]` `pericfg: clock-controller@10002000`；`[PREL]` 同目录 `pll.h` `PERICFG_BASE (0x10002000)`）。
- 寄存器：`PERI_GLOBALCON_PDN0_SET = 0x08`、`PERI_GLOBALCON_PDN0_CLR = 0x10`、`PERI_GLOBALCON_PDN0_STA = 0x18`（`[CLK-P]` `peri_cg_regs`）。
- 门控位：`CLK_PERI_MSDC30_0` = **bit 13**，`CLK_PERI_MSDC30_1` = **bit 14**（`[CLK-P]` `pericfg_gates[]`；`[VCLK]` `GATE(PERI_MSDC30_0, ..., peri0_cg_regs, 13, 0)` / `(PERI_MSDC30_1, ..., 14, 0)`）。
- 极性：**使能 = 向 PDN0_CLR 写 1；关闭 = 向 PDN0_SET 写 1；PDN0_STA 对应位为 1 表示被门控**（`[CLK-G]` clk-gate.c：`mtk_cg_enable()` = `mtk_cg_clr_bit()`，`mtk_cg_disable()` = `mtk_cg_set_bit()`，`mtk_cg_bit_is_cleared()` = 已使能；pericfg 门用的是非 inv 的 `mtk_clk_gate_ops_setclr`）。LK 的做法一致：preloader 写 `PERI_PDN_CLR0 = 0xFFFFFFFF` 打开所有外设时钟（`[PREL]` pll.c `mt_pll_init` 末尾；`[LK]` `msdc_config_clksrc()` 里也写 `PERI_PDN_CLR0 = 0xFFFFFFFF`）。
- 复位位（MsdcDxe 不用，只用 MSDC_CFG_RST 软复位）：`PERI_GLOBALCON_RST0`（0x00）bit 19 = MSDC0、bit 20 = MSDC1（`[CLK-P]` `pericfg_rst_idx_map[]`）。

---

## 3. 时钟源选择（topckgen）

事实：
- topckgen 基址 `0x10210000`（`[DTS]` `topckgen: clock-controller@10210000`）。
- `CLK_CFG_3 = 0x70`（`_SET = 0x74`、`_CLR = 0x78`，`[CLK-T]`）：
  - **MSDC30_0_SEL（MSDC0）：bit [3:0]，4 位；门控位 bit 7**（`[CLK-T]` `MUX_GATE_CLR_SET_UPD(CLK_TOP_MSDC30_0_SEL, "msdc30_0_sel", msdc30_0_sel_parents, CLK_CFG_3, ..., 0, 4, 7, ...)`；`[VCLK]` `MUX(TOP_MUX_MSDC30_0, msdc30_0_sel, ..., 0x0070, 0, 4, 7)`）。
  - **MSDC30_1_SEL（MSDC1）：bit [10:8]，3 位；门控位 bit 15**（`[CLK-T]` `MUX_GATE_CLR_SET_UPD(CLK_TOP_MSDC30_1_SEL, ..., CLK_CFG_3, ..., 8, 3, 15, ...)`）。
  - 门控位极性：**0 = 时钟开，1 = 关**（`[CLK-G]` clk-mux.c：`mtk_clk_mux_enable_setclr()` 向 `clr_ofs` 写 `BIT(gate_shift)`，`mtk_clk_mux_disable_setclr()` 向 `set_ofs` 写；LK 黄金值 `CLK_CFG_3 = 0x07020202` 时 MSDC 在跑，bit 7/15 都是 0，`[PREL]`）。
  - 主线切父时钟用 `_CLR`/`_SET` 寄存器对（`[CLK-G]` clk-mux.c `mtk_clk_mux_set_parent_setclr_lock`），LK 直接对 `CLK_CFG_3` 做 RMW（`[LK]` `MSDC_SET_FIELD(CLK_CFG_3, MSDC_CLK_CFG_3_MSDC30_MASK, host->pll_mux_clk)`）。MsdcImplLib 采用 LK 的 RMW 写法（LK 在 MT6735 真机上验证过）。
- `CLK_CFG_2 = 0x60`：`msdc50_0_sel` bit [26:24]、门控位 bit 31（`[CLK-T]`）。主线 DTS 把它作为 mmc0 的 "hclk" 并在 `msdc_drv_probe` 里 `clk_prepare_enable(host->h_clk)`（`[DTS]` mmc0 `clocks = <&pericfg CLK_PERI_MSDC30_0>, <&topckgen CLK_TOP_MSDC50_0_SEL>`）；mmc1 的 "hclk" 是 `CLK_TOP_AXI_SEL`（`CLK_CFG_0` bit [2:0]，门控 bit 7，系统总线时钟，始终开着）。LK 黄金值 `CLK_CFG_2 = 0x01010100`（bit 31 = 0，已开）。

### 3.1 父时钟表

MSDC30_0_SEL（index = `CLK_CFG_3[3:0]`）——父时钟名顺序来自 `[CLK-T]` `msdc30_0_sel_parents[]` 和 `[VCLK]` `msdc30_0_parents[]`（两者一致）：

| sel | 名称 | 频率（由 §4 的 PLL 值算出） | LK `hclks_msdc50[]` |
|---|---|---|---|
| 0 | clk26m | 26 MHz | 26 MHz |
| 1 | msdcpll | 800.8 MHz | 800 MHz |
| 2 | msdcpll_d2 | 400.4 MHz | 400 MHz（**LK 默认，MSDC50_CLKSRC_400MHZ**） |
| 3 | msdcpll_d4 | 200.2 MHz | 200 MHz |
| 4 | syspll2_d2 | 182.0 MHz | 182 MHz |
| 5 | syspll1_d4 | 136.5 MHz | 136 MHz |
| 6 | univpll1_d4 | 156.0 MHz | 156 MHz |
| 7 | univpll_d3 | 416.0 MHz | 416 MHz |
| 8 | univpll_d26 | 48.0 MHz | 48 MHz |
| 9 | syspll2_d4 | 91.0 MHz | 91 MHz |
| 10 | univpll_d2 | 624.0 MHz | 624 MHz |
| 11–15 | 保留 | — | — |

MSDC30_1_SEL（index = `CLK_CFG_3[10:8]`）——`[CLK-T]` `msdc30_1_2_sel_parents[]`、`[VCLK]` `msdc30_1_parents[]`：

| sel | 名称 | 频率 | LK `hclks_msdc30[]` |
|---|---|---|---|
| 0 | clk26m | 26 MHz | 26 MHz |
| 1 | univpll2_d2 | 208.0 MHz | 208 MHz |
| 2 | msdcpll_d4 | 200.2 MHz | 200 MHz（**LK 默认，MSDC30_CLKSRC_200MHZ**） |
| 3 | syspll2_d2 | 182.0 MHz | 182 MHz |
| 4 | syspll1_d4 | 136.5 MHz | 136 MHz |
| 5 | univpll1_d4 | 156.0 MHz | 156 MHz |
| 6 | univpll_d26 | 48.0 MHz | 48 MHz |
| 7 | syspll2_d4 | 91.0 MHz | 91 MHz |

LK 的 `hclks_msdc50[] = {26M, 800M, 400M, 200M, 182M, 136M, 156M, 416M, 48M, 91M, 624M}`、`hclks_msdc30[] = {26M, 208M, 200M, 182M, 136M, 156M, 48M, 91M}` 来自 `[LK]` msdc.c 第 91–96 行。

分频链（事实，`[MT2701]` = `kernel/drivers/clk/mediatek/clk-mt2701.c`，与 MT6735 同一代 PLL，是被广泛验证的模型）：
- `syspll_d2 = mainpll/2`、`syspll_d3 = mainpll/3`、`syspll_d5 = mainpll/5`、`syspll_d7 = mainpll/7`
- `syspll1_dM = syspll_d2/M`（M = 2/4/8/16）→ `syspll1_d4 = mainpll/8`
- `syspll2_dM = syspll_d3/M`（M = 2/4/8）→ `syspll2_d2 = mainpll/6`、`syspll2_d4 = mainpll/12`
- `univpll_dN = univpll/N`（N = 2/3/5/7/26/52/108）；`univpll1_dM = univpll_d2/M` → `univpll1_d4 = univpll/8`；`univpll2_dM = univpll_d3/M` → `univpll2_d2 = univpll/6`
- `msdcpll_dN = msdcpll/N`（N = 2/4/8/16）

**注意（主线驱动的一个缺陷，与 UEFI 无关但会影响你对主线日志的解读）**：`[CLK-A]`/`[CLK-T]` 的 MT6735 驱动把 `syspll1_d4` 建模为 `mainpll/4`、`univpll1_d4` 建模为 `univpll/4`，与 `[MT2701]` 模型和 LK 的表都对不上（例如主线认为 univpll1_d4 = 312 MHz，LK 用 156 MHz）。MsdcImplLib 采用 `[MT2701]`/LK 的链。

---

## 4. PLL（apmixedsys）

事实：
- apmixedsys 基址 `0x10209000`（`[DTS]` `apmixedsys: clock-controller@10209000`）。
- 寄存器（`[CLK-A]` `apmixedsys_plls[]`、`[VCLK]` `plls[]`、`[PREL]` pll.h）：

| PLL | CON0 | CON1 | PWR_CON0 |
|---|---|---|---|
| MAINPLL | 0x210 | 0x214 | 0x21C |
| UNIVPLL | 0x220 | 0x224 | 0x22C |
| MSDCPLL | 0x240 | 0x244 | 0x24C |

- **频率公式**（`[VCLK]` clk-mt6735-pll.c `clk_sdm_pll_recalc_rate()` / `clk_univ_pll_recalc_rate()`，联发科自己的代码）：
  ```
  pcw     = CON1[20:0]                         （21 位，其中低 14 位是小数）
  posdiv  = pll_posdiv_map[CON0[6:4]]           map = {1, 2, 4, 8, 16, 16, 16, 16}
  vco     = round_up(26 MHz × pcw / 2^14)        （26 MHz = clk26m，DTS clk26m clock-frequency）
  rate    = vco / posdiv
  ```
  ARMPLL 是例外：postdiv 在 CON1[26:24]（`clk_arm_pll_recalc_rate()`），与 MSDC 无关。
- **主线 MT6735 驱动读 postdiv 的位置与厂商代码不同**：`[CLK-A]` 对所有 PLL 都用 `.pd_reg = CON1, pd_shift = 24`。preloader 实际写入 `MSDCPLL_CON1 = 0x810F6276`（注释 "800MHz"，`[PREL]` step 29），而 `mt_pll_post_init` 打印的黄金读回值是 `0x800F6276`（bit 24 = 0）：主线模型对前者算出 800.8 MHz（碰巧正确），对后者会算成 1601.6 MHz。厂商模型（postdiv 取 `CON0[6:4]`，黄金值 `MSDCPLL_CON0 = 0x00000111` → bit 4 = 1 → ÷2）对两者都得到 800.8 MHz，并同时复现三个厂商注释（1092 / 1248 / 800 MHz）。主线 MT8173 驱动（`clk-mt8173-apmixedsys.c`）对 MSDCPLL/MAINPLL/UNIVPLL 也用 CON0[6:4]，佐证厂商模型。**MsdcImplLib 用厂商模型**，并在构造函数里把三个 PLL 的 CON0/CON1 和算出的频率打进日志（RISKS.md 第 2 条）。
- preloader 写入的值（`[PREL]` `mt_pll_init` 第 1415–1445 行；这是 LK 继承的状态，LK 的 `msdc_config_clksrc()` 注释也写明 "perloader will pre-set msdc pll"）：

| PLL | CON0（黄金值） | CON1（写入值） | pcw | posdiv | 频率 |
|---|---|---|---|---|---|
| MAINPLL | 0xF1000101 | 0x800A8000（"1092MHz"） | 0x0A8000 = 688128 | ÷1 | **1092.0 MHz** |
| UNIVPLL | 0xFF000011 | 0x81180000（黄金打印 0x80180000） | 0x180000 = 1572864 | ÷2 | **1248.0 MHz** |
| MSDCPLL | 0x00000111 | 0x810F6276（"800MHz"；黄金打印 0x800F6276） | 0x0F6276 = 1009270 | ÷2 | **800.8 MHz** |

  计算：MSDCPLL：26 000 000 × 1 009 270 / 16384 = 1 601 624 755.9 → 向上取整 1 601 624 756 → ÷2 = **800 812 378 Hz**；msdcpll_d2 = 400 406 189 Hz，msdcpll_d4 = 200 203 094 Hz。MAINPLL：26 000 000 × 688 128 / 16384 = 1 092 000 000（整除）。UNIVPLL：26 000 000 × 1 572 864 / 16384 = 2 496 000 000 → ÷2 = 1 248 000 000。

推断（标注）：V168 的 preloader/LK 与 SoCXin 仓库里的 MT6735 preloader 使用相同的 PLL 值——这是 SoC 级初始化代码，各手机通常不改，但**未在 V168 真机读回**。核对方法见 RISKS.md 第 2 条（MsdcImplLib 构造函数会把三个 PLL 的实测频率打进日志）。

---

## 5. 在 UEFI 里读出 MSDC0 当前源时钟频率（LK 已初始化）

LK 对 MSDC0 做的事（`[LK]`）：`msdc_config_clksrc()` 默认不改 mux（"Perloader and LK use default clock is ok"），即 preloader 留下的 `CLK_CFG_3[3:0] = 2`（msdcpll_d2，400 MHz，`MSDC50_CLKSRC_DEFAULT = MSDC50_CLKSRC_400MHZ`）；若 LK 走 HS400 路径则可能把 mux 改成 1（msdcpll，800 MHz，`MTK_HS400_USED_800M`）。因此**不要假设，要读寄存器**。读法（MsdcImplLib 的 `GetSourceClockRate()` 就是这个过程）：

```
1. sel = MmioRead32(0x10210070) & 0xF                  // CLK_CFG_3[3:0]
2. 按 §3.1 的表得到 (PLL, 分频 num/den)
3. con0 = MmioRead32(0x10209000 + PLL_CON0)
   con1 = MmioRead32(0x10209000 + PLL_CON1)
   pcw    = con1 & 0x1FFFFF
   postdiv = {1,2,4,8,16,16,16,16}[(con0 >> 4) & 7]
   vco = 26000000 * pcw
   if (vco & 0x3FFF) vco += 0x4000
   vco >>= 14
   f_pll = vco / postdiv
4. f_src = f_pll * num / den
```

例子：`CLK_CFG_3 = 0x07020202` → sel = 2 → msdcpll_d2 → `MSDCPLL_CON0 = 0x111` → postdiv = 2，`CON1 = 0x810F6276` → pcw = 1009270 → f_pll = 800 812 378 Hz → **f_src = 400 406 189 Hz**。

由此推出 MsdcDxe 实际的卡时钟（`MsdcSetMclk()` 公式：`Hz >= src` → 不分频；`Hz >= src/2` → src/2；否则 `Div = ceil(src/(4·Hz))`，sclk = (src/4)/Div）：

| 主机 | 源 | 400 kHz 请求 | 50 MHz 请求 |
|---|---|---|---|
| MSDC0 | msdcpll_d2 = 400.4 MHz | Div = 251 → 398.8 kHz | Div = 3 → **33.4 MHz** |
| MSDC0（LK 走过 HS400 路径） | msdcpll = 800.8 MHz | Div = 501 → 400.0 kHz | Div = 5 → 40.0 MHz |
| MSDC1 | msdcpll_d4 = 200.2 MHz | Div = 126 → 397.2 kHz | Div = 2 → **25.0 MHz**（因为 200.2 MHz 略高于 200 MHz，`ceil(200.2/200) = 2`） |
| MSDC1（可选：sel 6 = univpll_d26 = 48 MHz） | 48 MHz | Div = 30 → 400.0 kHz | 不分频 → 48 MHz |

MSDC1 默认用 sel 2（LK 默认）；如果想更快可以改成 sel 6（univpll_d26 = 48 MHz，标准 SD 时钟，与 UNIVPLL 的其他使用者共享分频器但不改 PLL），这是可选项，见 RISKS.md。

---

## 6. MSDC1（TF 卡）完整上电顺序

### 6.1 稳压器（MT6328）

- V168 的供电与参考板 Doogee X5 Pro **相反**（`[DTS]` mt6735-v168-min.dts `&mmc1` 注释 "Rail order is board-specific ... measured on the running Android system"）：
  - `vmmc-supply = <&mt6328_vmch_reg>` → **VMCH = 卡的 VDD**（可选 2.9 / 3.0 / 3.3 V）
  - `vqmmc-supply = <&mt6328_vmc_reg>` → **VMC = I/O 轨**（可选 1.8 / 2.9 / 3.0 / 3.3 V；MT6328 上只有 VMC 能到 1.8 V）
  - eMMC（`&mmc0`）：`vmmc-supply = <&mt6328_vemc33_reg>`（VEMC 3.3 V，`regulator-boot-on`），`vqmmc-supply = <&mt6328_vio18_reg>`（VIO18 固定 1.8 V，即 eMMC 的 VCCQ 恒为 1.8 V）
- MT6328 寄存器（给 PMIC 任务核对用；`kernel/drivers/regulator/mt6328-regulator.c`、`include/linux/mfd/mt6328/registers.h`、`[DTS]` mt6328.dtsi）：

| 稳压器 | 使能寄存器/位 | 电压选择 | 电压表 | 爬升延迟 |
|---|---|---|---|---|
| VMC | `VMC_CON0` 0x0A20 bit 1 | `DLDO_ANA_CON0` 0x0A6A [5:4] | {1.8, 2.9, 3.0, 3.3 V} | 44 µs |
| VMCH | `VMCH_CON0` 0x0A1C bit 1 | `ADLDO_ANA_CON12` 0x0A66 [5:4] | {2.9, 3.0, 3.3 V} | 44 µs |
| VEMC3V3 | `VEMC_3V3_CON0` 0x0A24 bit 1 | `ADLDO_ANA_CON11` 0x0A64 [5:4] | {1.8, 2.9, 3.0, 3.3 V} | 264 µs |

- EDK2 里只通过 `gMediaTekPmicProtocol` 操作，名字用 `ldo_vmc`、`ldo_vmch`、`ldo_vemc`（由并行任务实现；主线名是 `ldo_vmc`/`ldo_vmch`/`ldo_vemc_3v3`，U-Boot 名是 `ldo_vmc`/`ldo_vmch`/`ldo_vemc3v3`——名字以 PMIC 任务为准）。
- UEFI 阶段只需要 3.3 V 信令（MsdcDxe 不做 UHS/1.8 V 切换）：**VMC = 3.3 V，VMCH = 3.3 V**。

### 6.2 顺序（MsdcImplLib + MsdcDxe 实际执行的顺序）

1. **引脚复用**（`InitGpio(1)`）：GPIO166–171 设为功能 1（见 §7）。LK 很可能已经把这几个脚设成 MSDC1 功能或 GPIO；重设是幂等的。
2. **时钟**（`ClockControl(1, TRUE)`）：
   - `CLK_CFG_3`：清 bit 15（开 mux 门控），并把 [10:8] 设为 2（msdcpll_d4，LK 默认），RMW 一次写入；
   - pericfg：向 `0x10002010`（PDN0_CLR）写 `BIT14`（开 MSDC30_1 门控）。
3. **控制器初始化**（MsdcDxe `MsdcInit`）：MSDC_CFG 置 MODE|CCKPD|PIO → 软复位 → 清 FIFO → 清中断 → PAD_TUNE0(0xf0)=0 → IOCON=0 → PATCH_BIT0/1 → EMMC50_CFG0.CFCSTS_SEL → PAD_TUNE0 置 RD_SEL|CMD_SEL → SDC_CFG 总线宽度 1。
4. **电源**（`SdCardIdentification` 开头，`PowerControl(1, TRUE)`）：VMCH 设 3.3 V、VMC 设 3.3 V → 使能 **VMCH（VDD）** → 使能 **VMC（I/O）**（与 Linux mmc core 顺序一致：先 vmmc 后 vqmmc；`[DTS]` mt6328.dtsi 的爬升延迟 44 µs）。
5. 等 20 ms（上游 `MicroSecondDelay (20000)`，满足 SD 规范 "VDD 稳定后 ≥1 ms"）。
6. `MsdcSetMclk(400 kHz)`（约 397 kHz），然后 CMD0 → CMD8 → ACMD41 → CMD2 → CMD3 → CMD7 → CMD6(high speed) → CMD13 → `MsdcSetMclk(50 MHz)`（实际 25 MHz）。

注意：上游 MsdcDxe 先调 `InitGpio`/`ClockControl`/`MsdcInit`，再调 `PowerControl`。SD 规范要求 VDD 先于 CMD0 至少 1 ms，上面的顺序满足（电源在第 4 步，CMD0 在第 6 步）。引脚/时钟先于电源没有问题：这些 MSDC 引脚在 VMC 断电时由控制器驱动为低，不会误触发卡。

### 6.3 卡检测

- 参考板 Doogee X5 Pro 用 `cd-gpios = <&pio 5 GPIO_ACTIVE_LOW>`（`kernel/.../mt6735p-doogee-x5pro.dts` 第 125 行）。
- **V168 上 GPIO5 不能用**：`[DTS]` mt6735-v168-min.dts `&mmc1` 注释（Round 99c）："the card-detect pad of this board never changes state -- measured gpio-5 == lo both with an empty slot and with a card inserted"，因此主线改用 `broken-cd`（轮询）。
- 结论：UEFI 里**不要依赖 CD 引脚**，直接按"卡始终在场"探测；没有卡时命令超时，MsdcDxe 会跳过该主机（上游行为；复制版把所有等待都加了上限，不会挂死）。

### 6.4 MSDC1 引脚

| 信号 | GPIO | 功能号 | 来源 |
|---|---|---|---|
| MSDC1_CMD | 166 | 1 | `[DTS]` mt6735.dtsi `mmc1_pins_default`：`PINMUX_GPIO166__FUNC_MSDC1_CMD` |
| MSDC1_CLK | 167 | 1 | `PINMUX_GPIO167__FUNC_MSDC1_CLK` |
| MSDC1_DAT0 | 168 | 1 | `PINMUX_GPIO168__FUNC_MSDC1_DAT0` |
| MSDC1_DAT1 | 169 | 1 | `PINMUX_GPIO169__FUNC_MSDC1_DAT1` |
| MSDC1_DAT2 | 170 | 1 | `PINMUX_GPIO170__FUNC_MSDC1_DAT2` |
| MSDC1_DAT3 | 171 | 1 | `PINMUX_GPIO171__FUNC_MSDC1_DAT3` |

`include/dt-bindings/pinctrl/mediatek,mt6735-pinctrl.h` 中这些宏都定义为 `MTK_PIN_NO(n) | 1`；`pinctrl-mtk-mt6735.h` 中 GPIO166–171 的 `MTK_FUNCTION(1, ...)` 名称与上表一致。

MSDC0（eMMC，供参考，`[DTS]` `mmc0_pins_default`）：CMD 172、DSL 173、CLK 174、DAT0–7 = 175–182、RSTB 183，功能号全部为 1。

---

## 7. MT6735 pinctrl 寄存器布局（与上游 GpioDxe 的差异）

### 7.1 MT6735 的真实布局（事实）

- pinctrl（GPIO）基址 **`0x10211000`**：`[DTS]` mt6735.dtsi `pio: pin-controller@10211000` 的第一个 `reg`（`reg-names = "gpio"`）；`0x10005000` 是 `"eint"` 块。LK 的 `include/platform/mt_reg_base.h`：`#define GPIO_BASE (0x10211000) //(0x10005000)`（旧地址被注释掉）。上游唯一的 MT6735 平台 `Platforms/Lenovo/a850lcPkg/Library/MemoryMapLib/MemoryMapLib.c` 也把 `"Pinctrl"` 映射到 `0x10211000`。
- 方向/数据寄存器（`[PINCTL]` pinctrl-mt6735.c）：`GPIO_DIR = 0x000`、`GPIO_DOUT = 0x100`、`GPIO_DIN = 0x200`，每 32 个引脚一个 0x10 步长的寄存器（`PIN_FIELD(0, 203, GPIO_DIR, 0x10, 0, 1)`），每脚 1 bit。这部分与上游 GpioDxe 的 `DirOffset/DataOutOffset/DataInOffset` 一致。
- **模式寄存器**（`[PINCTL]` `mt6735_pin_mode_range[]`，`[UBOOT]` pinctrl-mt6735.c 同）：
  - `GPIO_MODE1 = 0x300`，`GPIO_MODE2 = 0x310`，…，`GPIO_MODE21 = 0x430`（每个寄存器步长 0x10，共 21 个）。
  - **每个引脚 3 bit，每个 32 位寄存器放 10 个引脚**：引脚 n（n = 0…203）落在 `0x300 + (n / 10) * 0x10`；`n % 10 = 0…4` 在低 16 位，bit = `(n % 10) * 3`（0/3/6/9/12）；`n % 10 = 5…9` 在高 16 位，bit = `16 + (n % 10 - 5) * 3`（16/19/22/25/28）。即 `PIN_FIELD(0, 4, GPIO_MODE1, 0, 0, 3)`、`PIN_FIELD(5, 9, GPIO_MODE1, 0, 16, 3)`，以此类推。
  - 写法是**普通读-改-写**（`[PINCTL]` pinctrl-mtk-common-v2.c `mtk_hw_set_value()` → `mtk_rmw()`），**没有 set/reset 寄存器对**。
  - 功能号 0 = GPIO，1…7 = 外设功能；MSDC 引脚全部是功能 1。

### 7.2 上游 GpioDxe 假设的布局（事实）

`Silicon/MediaTek/MediaTekPkg/Drivers/GpioDxe/GpioDxe.c`：`PIN_MODE_OFFSET(pin) = (pin / 8) * 0x10`，`PIN_MODE_BIT(pin) = (pin % 8) * 4`，掩码 `0x7 << bit`，并分别向 `ModeOffset + SetOffset (0x4)` 和 `ModeOffset + ResetOffset (0x8)` 写 1 来置位/清位。这是 MT6768/MT6789 的布局（主线 `pinctrl-mt6765.c` 是 `PIN_FIELD(0, 202, 0x300, 0x10, 0, 4)`，即 4 bit/8 脚）。上游 `MT6735Pkg/Library/GpioImplLib/GpioImplLib.c` 只是照抄了这些偏移（`ModeOffset = 0x300`、`SetOffset = 0x4`、`ResetOffset = 0x8`），上游没有任何 MT6735 平台调用过 `SetMode()`（`a850lcPkg` 根本没有编入 GpioDxe/MsdcDxe）。

后果举例：`SetMode(166, 1)` 在上游 GpioDxe 里会写 `0x10211440`（0x300 + 20×0x10，已超出最后一个模式寄存器 0x430）的 bit 24，而 GPIO166 真正的模式位在 **`0x10211400` bit [18:16]**。因此在 MT6735 上 `MtkGpio->SetMode()` 不能用来做引脚复用；MsdcImplLib 直接对 0x10211000 做 RMW（lead 已确认）。

### 7.3 通用写法（供 USB 等后续驱动复用）

```
reg  = 0x10211000 + 0x300 + (pin / 10) * 0x10
bit  = (pin % 10 < 5) ? (pin % 10) * 3 : 16 + (pin % 10 - 5) * 3
val  = MmioRead32(reg)
val  = (val & ~(7 << bit)) | (mode << bit)
MmioWrite32(reg, val)
```

| 用途 | 引脚 | 功能 | 寄存器 | 位段 | 写入值 |
|---|---|---|---|---|---|
| MSDC1_CMD | 166 | 1 | 0x10211400 | [18:16] | 0x00010000 |
| MSDC1_CLK | 167 | 1 | 0x10211400 | [21:19] | 0x00080000 |
| MSDC1_DAT0 | 168 | 1 | 0x10211400 | [24:22] | 0x00400000 |
| MSDC1_DAT1 | 169 | 1 | 0x10211400 | [27:25] | 0x02000000 |
| MSDC1_DAT2 | 170 | 1 | 0x10211410 | [2:0] | 0x00000001 |
| MSDC1_DAT3 | 171 | 1 | 0x10211410 | [5:3] | 0x00000008 |
| MSDC0_CMD | 172 | 1 | 0x10211410 | [8:6] | 0x00000040 |
| MSDC0_DSL | 173 | 1 | 0x10211410 | [11:9] | 0x00000200 |
| MSDC0_CLK | 174 | 1 | 0x10211410 | [14:12] | 0x00001000 |
| MSDC0_DAT0–DAT4 | 175–179 | 1 | 0x10211410 | [18:16]/[21:19]/[24:22]/[27:25]/[30:28] | — |
| MSDC0_DAT5–DAT7 | 180–182 | 1 | 0x10211420 | [2:0]/[5:3]/[8:6] | — |
| MSDC0_RSTB | 183 | 1 | 0x10211420 | [11:9] | 0x00000200 |
| **USB_DRVVBUS（USB VBUS 使能）** | **83** | **2** | **0x10211380** | **[11:9]** | **0x00000400**（清 [11:9] 后置 bit 10） |
| USB IDDIG（OTG ID） | 0 | 1 | 0x10211300 | [2:0] | 0x00000001 |

关于 DRVVBUS 的依据：`[DTS]` mt6735-v168-min.dts `&pio { usb_otg_pins }`：`pinmux = <PINMUX_GPIO83__FUNC_USB_DRVVBUS>`，注释 "VBUS GPIO83 vendor drvvbus_gpio = <0x53 0x02> => pin 83, mode 2 = USB_DRVVBUS"，以及 "/sys/devices/virtual/misc/mtgpio/pin: pin 83 = 20001110 -> MODE 2"；`pinctrl-mtk-mt6735.h` GPIO83 `MTK_FUNCTION(2, "USB_DRVVBUS")`。83 / 10 = 8 → `0x300 + 0x80 = 0x380`；83 % 10 = 3 → bit 3×3 = 9。这个 5 V 开关由控制器 DRVVBUS 输出驱动，DTS 注释特别提醒**不要把 GPIO83 请求成普通 GPIO**（会把它复用回模式 0 并和硬件功能打架），只需把模式设为 2。

推断（标注）：模式寄存器用 3 bit 是从主线 pinctrl 驱动和 U-Boot 驱动两处独立来源得到的，但没有 MT6735 寄存器手册可查；两处来源的表在引脚 182–184 上互相矛盾（U-Boot 的表把 182 写成 0x420 bit 9、183/184 都写成 bit 12，明显是抄写错误；主线是均匀的 3 bit 步长），本文件和代码采用主线（均匀步长）的版本。

---

## 8. `MsdcInit` 里写死的 PATCH_BIT 取值对 MT6735 是否适用

### 8.1 `MSDC_PATCH_BIT0 = 0x403c0446`

- 上游值按位拆开（位定义见 `[SD]` `MSDC_PATCH_BIT_*`）：BIT1 `ODDSUPP`（8 位总线的奇数支持）、BIT2 `DIS_WRMON`、BIT6 `DESCUP_SEL`、[14:10] `CKGEN_MSDC_DLY_SEL = 1`、[21:18] `BUSYDLY = 15`、BIT30 `DECRCTMO`。
- 主线 `msdc_init_hw()`（`[SD]` 第 1944–1963 行）对**所有**兼容表都写这组值：`val = ODDSUPP | DIS_WRMON | DESCUP_SEL | FIELD_PREP(BUSYDLY, 15) | DECRCTMO | FIELD_PREP(CKGEN_MSDC_DLY_SEL, 1)` = **0x403C0446**，与上游完全一致；主线在 V168 真机上跑通。
- U-Boot 的 MT6735 端口（`[UBOOT]` msdc_init_hw 第 1517 行）写 `0x403c0046`，唯一差别是 `CKGEN_MSDC_DLY_SEL = 0`；该端口也在真机上验证过。
- 结论：**0x403c0446 适用**，保持。`CKGEN_MSDC_DLY_SEL` 0/1 两种取值都有真机验证。
- 已知差异（未采用）：主线/U-Boot 在 `data_tune && !top_base` 时还会把 `PATCH_BIT0[9:7]`（`MSDC_INT_DAT_LATCH_CK_SEL`）设为 DTS 的 `mediatek,latch-ck`（V168 为 1，`[DTS]` `&mmc0`），即 `0x403C04C6`（= 0x403C0446 | (1 << 7)）；上游 MsdcDxe 没有做这一步（保持 0）。`latch-ck` 只影响 HS200/HS400 等高速时序的内部锁存，默认速度 50 MHz 以下无关，LK 默认也用 0。保持上游写法。

### 8.2 `MSDC_PATCH_BIT1 = 0xffff4089`

- 按位拆开（`[SD]` `MSDC_PATCH_BIT1_*`）：[2:0] `WRDAT_CRC_TACNTR = 1`、[5:3] `CMDTA = 1`、BIT7 `BUSY_CHECK_SEL = 1`、[11:8] `STOP_DLY = 0`、BIT14 `DDR_CMD_FIX_SEL`、BIT16 `SINGLE_BURST`、[18:17] `RSVD20 = 3`、BIT19 `AUTO_SYNCST_CLR`、BIT20 `MARK_POP_WATER`、BIT21 `LP_DCM_EN`、BIT22 `RSVD3`、BIT23 `AHB_GDMA_HCLK`、[31:24] `MSDC_CLK_ENFEAT = 0xFF`。
- U-Boot 的 MT6735 端口写**完全相同的 `0xffff4089`**（`[UBOOT]` 第 1518 行，真机验证）。
- 主线对 mt6735_compat 计算出的值：`1 | (1 << 3) | DDR_CMD_FIX_SEL | BUSY_CHECK_SEL（因为 busy_check = false，主线写法是 `if (!busy_check) pb1_val |= BUSY_CHECK_SEL`）| RSVD20 | AUTO_SYNCST_CLR | MARK_POP_WATER | LP_DCM_EN | RSVD3 | AHB_GDMA_HCLK` = **0xFE4089**；`EMMC50_CFG2.AXI_SET_LEN == 0` 时再加 `SINGLE_BURST`（BIT16）= **0xFF4089**。与 0xffff4089 的差别只有两处：主线不置 `MSDC_CLK_ENFEAT[31:24]`（保持复位值 0），`SINGLE_BURST` 视 `EMMC50_CFG2` 而定。
- 结论：**0xffff4089 适用**（它是主线值的超集，且在 MT6735 真机验证过）。其中 BIT7 = 1 正是 `mt6735_compat.busy_check = false` 要求的（上游 `if (gPlatformInfo.BusyCheck) ClrBits(BUSYCHECKSEL)` 在 BusyCheck = FALSE 时不动它）。

### 8.3 `MSDC_PATCH_BIT2`

- 主线对 mt6735 置 `MSDC_PB2_SUPPORT_64G`（BIT1，`mt6735_compat.support_64g = true`，`[SD]` 第 2022–2023 行）；`async_fifo = false` 时其余位保持复位值。
- U-Boot 端口不碰 PATCH_BIT2。
- 上游 MsdcDxe 从不写 BIT1。复制版按主线补上（低风险：主线在 V168 验证过）。
- **冲突点**：`[UBOOT]` 的 `mt6735_compat.async_fifo = true`，而主线是 `false`。两者都在真机跑通；MsdcImplLib 按主线取 `AsyncFifo = FALSE`（见 RISKS.md）。

### 8.4 其余初始化值（三方一致）

`PAD_TUNE0 = 0` 再置 `RD_SEL(BIT13) | CMD_SEL(BIT21)`（data_tune 路径）、`MSDC_IOCON = 0`、`EMMC50_CFG0` 置 `CFCSTS_SEL = BIT4`、`SDC_CFG` 置 `SDIO` 清 `SDIOIDE`——`[SD]` `msdc_init_hw()`、`[UBOOT]` `msdc_init_hw()`、上游 `MsdcInit()` 三者一致。

---

## 9. `mt6735_compat` 到 `MSDC_PLATFORM_INFO` 的映射

| `mt6735_compat`（`[SD]` 第 554–565 行） | `MSDC_PLATFORM_INFO` 字段 | 取值 |
|---|---|---|
| `clk_div_bits = 12` | （无字段；决定 MsdcDxe 的 CKMOD/CKDIV 位段） | 掩码已匹配，不改 |
| `pad_tune_reg = MSDC_PAD_TUNE0` | `MsdcPadTuneReg` | `0xf0` |
| `needs_top_base` 未设置（false） | `UseTop` | `FALSE` |
| `data_tune = true` | （无字段；MsdcDxe 始终走 data-tune 路径） | — |
| `async_fifo = false` | `AsyncFifo` | `FALSE`（U-Boot 为 true，见 §8.3） |
| `busy_check = false` | `BusyCheck` | `FALSE` |
| `stop_clk_fix = false` | `StopClkFix` | `FALSE` |
| `enhance_rx = false` | `EnhanceRx` | `FALSE` |
| `support_64g = true` | （无字段） | 复制版 MsdcDxe 直接置 PATCH_BIT2.BIT1 |
| `tuning_step` 默认 0 | `TuningStep[2]` | `{0, 0}`（仅在 `UseTop = TRUE` 时有意义） |
| 主机数 | `NumberOfHosts` | `2` |
