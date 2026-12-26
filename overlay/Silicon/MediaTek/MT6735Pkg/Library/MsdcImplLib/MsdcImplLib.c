/**
  @file
  MT6735 (MT6735T, V168) implementation of MsdcImplLib for the upstream
  MediaTek MsdcDxe driver (MediaTekPkg/Drivers/MsdcDxe).

  Platform wiring assumed by this library:
    - MSDC0 (0x11230000) = eMMC, 8-bit, already powered and clocked by LK.
    - MSDC1 (0x11240000) = microSD slot, 4-bit, never initialised by LK.
    - PMIC = MT6328 behind gMediaTekPmicProtocol (regulator names are the
      lower-case "ldo_*" names used by the upstream MT6328 PMIC driver).

  Every hard-coded register fact below is taken from one of these sources:
    [DTS]    linux/arch/arm64/boot/dts/mediatek/mt6735.dtsi,
             mt6735-v168-min.dts, mt6328.dtsi
    [PINCTL] linux/drivers/pinctrl/mediatek/pinctrl-mt6735.c,
             include/dt-bindings/pinctrl/mediatek,mt6735-pinctrl.h
    [CLK-P]  linux/drivers/clk/mediatek/clk-mt6735-pericfg.c
    [CLK-T]  linux/drivers/clk/mediatek/clk-mt6735-topckgen.c
    [CLK-A]  linux/drivers/clk/mediatek/clk-mt6735-apmixedsys.c
    [CLK-G]  linux/drivers/clk/mediatek/clk-gate.c, clk-mux.c, clk-pll.c
    [MT2701] linux/drivers/clk/mediatek/clk-mt2701.c (same PLL generation,
             authoritative parent chain for syspllN_dM / univpllN_dM)
    [SD]     linux/drivers/mmc/host/mtk-sd.c (mt6735_compat)
    [UBOOT]  LumiPlayground/u-boot drivers/mmc/mtk-sd.c, drivers/clk/mediatek/clk-mt6735.c
    [VCLK]   vendor kernel drivers/clk/mediatek/clk-mt6735.c, clk-mt6735-pll.c
             (MediaTek's own PLL recalc code for this SoC)
    [PREL]   MT6735 preloader platform/mt6735/src/drivers/pll.c (the values LK
             inherits: "GS" golden prints and the CON1 writes)
    [LK]     MT6735 LK platform/mt6735/msdc.c (hclks_msdc50/30 tables,
             msdc_config_clksrc) and pll.h register offsets

  Register facts used here:
    pericfg   0x10002000 [DTS pericfg node]
              PDN0_SET 0x08 / PDN0_CLR 0x10 / PDN0_STA 0x18 [CLK-P peri_cg_regs,
              LK pll.h PERI_PDN_SET0/CLR0/STA0]. Bit 13 = msdc30_0, bit 14 =
              msdc30_1 [CLK-P pericfg_gates]. Polarity: writing 1 to PDN0_CLR
              enables the clock, PDN0_SET disables it, PDN0_STA bit set means
              gated [CLK-G mtk_cg_enable = clr_bit, mtk_cg_bit_is_cleared].
              LK enables everything with PERI_PDN_CLR0 = 0xFFFFFFFF [PREL].
    topckgen  0x10210000 [DTS topckgen node]
              CLK_CFG_3 = 0x70: MSDC30_0_SEL = bits [3:0], gate bit 7;
              MSDC30_1_SEL = bits [10:8], gate bit 15 [CLK-T MUX_GATE_CLR_SET_UPD
              entries, VCLK TOP_MUX_MSDC30_0/1 (0x0070, 0, 4, 7) / (0x0070, 8, 3, 15)].
              Gate bit 0 = clock enabled, 1 = disabled [CLK-G mtk_clk_mux_enable_setclr
              writes the _CLR register, disable writes _SET; LK golden
              CLK_CFG_3 = 0x07020202 has bits 7/15 clear while MSDC runs].
              The mux is changed with a plain read-modify-write of CLK_CFG_3,
              exactly like LK's MSDC_SET_FIELD(CLK_CFG_3, ...) [LK].
              CLK_CFG_2 = 0x60: msdc50_0_sel bits [26:24], gate bit 31 [CLK-T];
              mainline DT calls this clock mmc0 "hclk" and enables it [DTS
              mmc0 clocks, SD msdc_of_clock_parse]; LK golden CLK_CFG_2 =
              0x01010100 has bit 31 clear.
    apmixedsys 0x10209000 [DTS apmixedsys node]
              MSDCPLL CON0 0x240 / CON1 0x244 / PWR 0x24c, MAINPLL 0x210/0x214/0x21c,
              UNIVPLL 0x220/0x224/0x22c [CLK-A apmixedsys_plls, VCLK plls[], LK pll.h].
              PLL rate [VCLK clk_sdm_pll_recalc_rate / clk_univ_pll_recalc_rate]:
                pcw     = CON1[20:0]
                posdiv  = pll_posdiv_map[CON0[6:4]], map = {1, 2, 4, 8, 16, 16, 16, 16}
                vco     = round_up(26 MHz * pcw / 2^14)
                rate    = vco / posdiv
              fin = 26 MHz (clk26m [DTS clk26m clock-frequency 26000000]).
              NOTE: the mainline MT6735 clock driver reads posdiv from CON1[26:24]
              instead [CLK-A .pd_reg = CON1, pd_shift 24]. The preloader writes
              MSDCPLL_CON1 = 0x810F6276 ("800MHz") but prints 0x800F6276 as the
              golden read-back value [PREL]; the mainline model turns the latter
              into 1601 MHz. The vendor model above yields 800 MHz for both
              (MSDCPLL_CON0 = 0x00000111 -> posdiv 2) and reproduces all three
              vendor comments (1092 / 1248 / 800 MHz), so it is the one used here.
    pinctrl   0x10211000 [DTS pio node "gpio" reg, LK mt_reg_base.h GPIO_BASE;
              0x10005000 is the EINT block, not GPIO].
              Mode registers: GPIO_MODE1 = 0x300, +0x10 per register, 10 pins per
              register, 3 bits per pin: pins n%10 = 0..4 at bits 0/3/6/9/12,
              pins n%10 = 5..9 at bits 16/19/22/25/28; plain read-modify-write
              [PINCTL mt6735_pin_mode_range PIN_FIELD(0,4,MODE1,0,0,3),
              PIN_FIELD(5,9,MODE1,0,16,3) ...; pinctrl-mtk-common-v2.c mtk_hw_set_value].
              This is NOT the 4-bit/8-pin set+clr layout the upstream GpioDxe
              implements (that one is MT6768/MT6789), so this library programs
              the mode registers directly instead of using MtkGpio.
              MSDC1: CMD 166, CLK 167, DAT0-3 168-171, function 1
              MSDC0: CMD 172, DSL 173, CLK 174, DAT0-7 175-182, RSTB 183,
              function 1 [DTS mmc0/1_pins_default, PINCTL header
              PINMUX_GPIO166__FUNC_MSDC1_CMD = MTK_PIN_NO(166) | 1].
**/

#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MsdcImplLib.h>

#include <Protocol/MtkPmic.h>

//
// Register bases
//
#define MT6735_PERICFG_BASE   0x10002000
#define MT6735_TOPCKGEN_BASE  0x10210000
#define MT6735_APMIXED_BASE   0x10209000
#define MT6735_PINCTRL_BASE   0x10211000

#define MT6735_CLK26M         26000000

//
// pericfg: PERI_GLOBALCON_PDN0 (set/clr/status)
//
#define PERI_PDN0_SET             0x008
#define PERI_PDN0_CLR             0x010
#define PERI_PDN0_STA             0x018
#define PERI_PDN0_MSDC30_0        BIT13
#define PERI_PDN0_MSDC30_1        BIT14

//
// topckgen: CLK_CFG_2 / CLK_CFG_3
//
#define CLK_CFG_2                 0x060
#define CLK_CFG_2_MSDC50_0_GATE   BIT31
#define CLK_CFG_3                 0x070
#define CLK_CFG_3_MSDC30_0_SEL    (0xF << 0)
#define CLK_CFG_3_MSDC30_0_GATE   BIT7
#define CLK_CFG_3_MSDC30_1_SEL    (0x7 << 8)
#define CLK_CFG_3_MSDC30_1_GATE   BIT15

// CLK_CFG_3[10:8] = 2 -> msdcpll_d4 (LK MSDC30_CLKSRC_DEFAULT)
#define MSDC30_1_SEL_MSDCPLL_D4   2

//
// apmixedsys: PLL CON0 / CON1
//
#define MSDCPLL_CON0              0x240
#define MSDCPLL_CON1              0x244
#define MAINPLL_CON0              0x210
#define MAINPLL_CON1              0x214
#define UNIVPLL_CON0              0x220
#define UNIVPLL_CON1              0x224

#define PLL_CON0_POSDIV_SHIFT     4
#define PLL_CON0_POSDIV_MASK      (0x7 << PLL_CON0_POSDIV_SHIFT)
#define PLL_CON1_PCW_MASK         0x1FFFFF
#define PLL_PCW_FBITS             14
#define PLL_POSTDIV_MAX_INDEX     7

//
// pinctrl: GPIO_MODE registers
//
#define GPIO_MODE_BASE            0x300
#define GPIO_MODE_REG_STRIDE      0x10
#define GPIO_MODE_PINS_PER_REG    10
#define GPIO_MODE_BITS            3
#define GPIO_MODE_LOW_HALF_PINS   5
#define GPIO_MODE_HIGH_HALF_SHIFT 16

#define MSDC1_GPIO_CMD            166
#define MSDC1_GPIO_CLK            167
#define MSDC1_GPIO_DAT0           168
#define MSDC1_GPIO_DAT3           171
#define MSDC0_GPIO_CMD            172
#define MSDC0_GPIO_DSL            173
#define MSDC0_GPIO_CLK            174
#define MSDC0_GPIO_DAT0           175
#define MSDC0_GPIO_DAT7           182
#define MSDC0_GPIO_RSTB           183
#define GPIO_MODE_MSDC            1

//
// MT6328 regulators (V168 wiring, mt6735-v168-min.dts &mmc0/&mmc1)
//
#define PMIC_REG_VEMC             "ldo_vemc"   // eMMC VCC (vemc_3v3, 3.3 V)
#define PMIC_REG_VMCH             "ldo_vmch"   // SD card VDD (2.9/3.0/3.3 V)
#define PMIC_REG_VMC              "ldo_vmc"    // SD I/O rail (1.8/2.9/3.0/3.3 V)
#define SD_IO_VOLTAGE_UV          3300000      // default speed / high speed signalling

//
// mt6735_compat (linux drivers/mmc/host/mtk-sd.c) mapped onto
// MSDC_PLATFORM_INFO:
//   clk_div_bits = 12   -> MsdcDxe's CKMOD[21:20] / CKDIV[19:8] masks fit
//   pad_tune_reg = MSDC_PAD_TUNE0 (0xf0)
//   needs_top_base = false -> UseTop = FALSE
//   async_fifo = false, busy_check = false, stop_clk_fix = false,
//   enhance_rx = false
//   (data_tune = true has no field: MsdcDxe always takes the data-tune path)
//
MSDC_PLATFORM_INFO gPlatformInfo = {
  .NumberOfHosts = 2,
  .UseTop = FALSE,
  .MsdcPadTuneReg = 0xf0,
  .TuningStep = {0, 0},
  .AsyncFifo = FALSE,
  .BusyCheck = FALSE,
  .StopClkFix = FALSE,
  .EnhanceRx = FALSE
};

typedef enum {
  Mt6735PllNone,
  Mt6735PllMsdc,
  Mt6735PllMain,
  Mt6735PllUniv
} MT6735_PLL;

typedef struct {
  MT6735_PLL Pll;
  UINT32     Num;   // rate = pll * Num / Den (Den 0 => fixed clk26m)
  UINT32     Den;
} MT6735_MSDC_CLK_PARENT;

//
// CLK_TOP_MSDC30_0_SEL parents, index = CLK_CFG_3[3:0]
// [CLK-T msdc30_0_sel_parents, VCLK msdc30_0_parents]
//   0 clk26m | 1 msdcpll | 2 msdcpll_d2 | 3 msdcpll_d4 | 4 syspll2_d2
//   5 syspll1_d4 | 6 univpll1_d4 | 7 univpll_d3 | 8 univpll_d26
//   9 syspll2_d4 | 10 univpll_d2
// Divider chains [MT2701]: syspll1_dM = syspll_d2/M = mainpll/(2*M),
// syspll2_dM = syspll_d3/M = mainpll/(3*M), univpll1_dM = univpll/(2*M),
// univpll2_dM = univpll/(3*M), msdcpll_dN = msdcpll/N.
// Cross-checked against LK hclks_msdc50[] = {26M, 800M, 400M, 200M, 182M,
// 136M, 156M, 416M, 48M, 91M, 624M} [LK].
//
STATIC CONST MT6735_MSDC_CLK_PARENT mMsdc30_0Parents[] = {
  { Mt6735PllNone, 1,  0 },   // clk26m
  { Mt6735PllMsdc, 1,  1 },   // msdcpll        800.8 MHz
  { Mt6735PllMsdc, 1,  2 },   // msdcpll_d2     400.4 MHz (LK default for MSDC0)
  { Mt6735PllMsdc, 1,  4 },   // msdcpll_d4     200.2 MHz
  { Mt6735PllMain, 1,  6 },   // syspll2_d2     182.0 MHz
  { Mt6735PllMain, 1,  8 },   // syspll1_d4     136.5 MHz
  { Mt6735PllUniv, 1,  8 },   // univpll1_d4    156.0 MHz
  { Mt6735PllUniv, 1,  3 },   // univpll_d3     416.0 MHz
  { Mt6735PllUniv, 1,  26 },  // univpll_d26     48.0 MHz
  { Mt6735PllMain, 1,  12 },  // syspll2_d4      91.0 MHz
  { Mt6735PllUniv, 1,  2 }    // univpll_d2     624.0 MHz
};

//
// CLK_TOP_MSDC30_1_SEL parents, index = CLK_CFG_3[10:8]
// [CLK-T msdc30_1_2_sel_parents, VCLK msdc30_1_parents]
// LK hclks_msdc30[] = {26M, 208M, 200M, 182M, 136M, 156M, 48M, 91M} [LK]
//
STATIC CONST MT6735_MSDC_CLK_PARENT mMsdc30_1Parents[] = {
  { Mt6735PllNone, 1,  0 },   // clk26m
  { Mt6735PllUniv, 1,  6 },   // univpll2_d2    208.0 MHz
  { Mt6735PllMsdc, 1,  4 },   // msdcpll_d4     200.2 MHz (LK default for MSDC1)
  { Mt6735PllMain, 1,  6 },   // syspll2_d2     182.0 MHz
  { Mt6735PllMain, 1,  8 },   // syspll1_d4     136.5 MHz
  { Mt6735PllUniv, 1,  8 },   // univpll1_d4    156.0 MHz
  { Mt6735PllUniv, 1,  26 },  // univpll_d26     48.0 MHz
  { Mt6735PllMain, 1,  12 }   // syspll2_d4      91.0 MHz
};

STATIC CONST UINT32 mMtkPosdivMap[PLL_POSTDIV_MAX_INDEX + 1] = {
  1, 2, 4, 8, 16, 16, 16, 16
};

STATIC MTK_PMIC_PROTOCOL *mPmic = NULL;

/**
  Read the current output rate of one APMIXED PLL.

  @param[in] Pll  The PLL to read.

  @return Rate in Hz (0 for an unknown PLL).
**/
STATIC
UINT64
MsdcGetPllRate (
  IN MT6735_PLL Pll
  )
{
  UINT32 Con0Ofs;
  UINT32 Con1Ofs;
  UINT32 Con0;
  UINT32 Con1;
  UINT32 Pcw;
  UINT32 Postdiv;
  UINT64 Vco;

  Con0Ofs = 0;
  Con1Ofs = 0;

  switch (Pll) {
    case Mt6735PllMsdc:
      Con0Ofs = MSDCPLL_CON0;
      Con1Ofs = MSDCPLL_CON1;
      break;
    case Mt6735PllMain:
      Con0Ofs = MAINPLL_CON0;
      Con1Ofs = MAINPLL_CON1;
      break;
    case Mt6735PllUniv:
      Con0Ofs = UNIVPLL_CON0;
      Con1Ofs = UNIVPLL_CON1;
      break;
    default:
      return 0;
  }

  Con0 = MmioRead32 (MT6735_APMIXED_BASE + Con0Ofs);
  Con1 = MmioRead32 (MT6735_APMIXED_BASE + Con1Ofs);

  Pcw     = Con1 & PLL_CON1_PCW_MASK;
  Postdiv = mMtkPosdivMap[(Con0 & PLL_CON0_POSDIV_MASK) >> PLL_CON0_POSDIV_SHIFT];

  Vco = (UINT64)MT6735_CLK26M * Pcw;
  if ((Vco & ((1ULL << PLL_PCW_FBITS) - 1)) != 0) {
    Vco += (1ULL << PLL_PCW_FBITS);
  }

  Vco >>= PLL_PCW_FBITS;

  return Vco / Postdiv;
}

/**
  Read the current rate of one MSDC clock parent.

  @param[in] Parent  The parent to evaluate.

  @return Rate in Hz.
**/
STATIC
UINT64
MsdcGetParentRate (
  IN CONST MT6735_MSDC_CLK_PARENT *Parent
  )
{
  UINT64 PllRate;

  if (Parent->Den == 0) {
    return MT6735_CLK26M;
  }

  PllRate = MsdcGetPllRate (Parent->Pll);
  if (PllRate == 0) {
    return MT6735_CLK26M;
  }

  return PllRate * Parent->Num / Parent->Den;
}

/**
  Return the current rate of the source clock selected for one MSDC host.

  The selection is only read here: LK (preloader mt_pll_init +
  msdc_config_clksrc) has already chosen a working parent for MSDC0, and
  ClockControl() picks one for MSDC1 before it is first used.

  @param[in]  Index  Host index (0 = MSDC0/eMMC, 1 = MSDC1/SD).
  @param[out] Hz     Source clock rate in Hz.
**/
VOID
GetSourceClockRate (
  UINT32 Index,
  UINTN *Hz)
{
  UINT32                          Reg;
  UINT32                          Sel;
  CONST MT6735_MSDC_CLK_PARENT    *Parent;
  UINT64                          Rate;

  Reg = MmioRead32 (MT6735_TOPCKGEN_BASE + CLK_CFG_3);

  if (Index == 0) {
    Sel = Reg & CLK_CFG_3_MSDC30_0_SEL;
    if (Sel >= ARRAY_SIZE (mMsdc30_0Parents)) {
      // CLK_CFG_3[3:0] values 11..15 are reserved; never seen on V168.
      DEBUG ((DEBUG_ERROR, "MsdcImplLib: MSDC0 source mux has reserved value %u, assuming clk26m\n", Sel));
      *Hz = MT6735_CLK26M;
      return;
    }

    Parent = &mMsdc30_0Parents[Sel];
  } else {
    Sel    = (Reg & CLK_CFG_3_MSDC30_1_SEL) >> 8;
    Parent = &mMsdc30_1Parents[Sel];
  }

  if (Parent->Den == 0) {
    DEBUG ((DEBUG_ERROR, "MsdcImplLib: MSDC%u source mux selects clk26m (sel %u)\n", Index, Sel));
  }

  Rate = MsdcGetParentRate (Parent);

  *Hz = (UINTN)Rate;

  //
  // V168: the clock tree the divisor is computed from, right before it is used.
  // Printed at ERROR so it is on screen next to MsdcDxe's "Hz/Mode/Div" line —
  // the INFO dump from the constructor has scrolled away by then. On the first
  // device test that line showed a ~7.6 GHz "source", which no PLL produces, so
  // the raw CON0/CON1 values are what has to be checked against the real chip.
  //
  DEBUG ((
    DEBUG_ERROR,
    "MSDC%u CLK: CLK_CFG_3=0x%x sel=%u -> %u.%03u MHz | msdcpll CON0=0x%x CON1=0x%x=%u MHz, mainpll CON0=0x%x CON1=0x%x=%u MHz, univpll CON0=0x%x CON1=0x%x=%u MHz\n",
    Index,
    Reg,
    Sel,
    (UINT32)(Rate / 1000000),
    (UINT32)((Rate % 1000000) / 1000),
    MmioRead32 (MT6735_APMIXED_BASE + MSDCPLL_CON0),
    MmioRead32 (MT6735_APMIXED_BASE + MSDCPLL_CON1),
    (UINT32)(MsdcGetPllRate (Mt6735PllMsdc) / 1000000),
    MmioRead32 (MT6735_APMIXED_BASE + MAINPLL_CON0),
    MmioRead32 (MT6735_APMIXED_BASE + MAINPLL_CON1),
    (UINT32)(MsdcGetPllRate (Mt6735PllMain) / 1000000),
    MmioRead32 (MT6735_APMIXED_BASE + UNIVPLL_CON0),
    MmioRead32 (MT6735_APMIXED_BASE + UNIVPLL_CON1),
    (UINT32)(MsdcGetPllRate (Mt6735PllUniv) / 1000000)
    ));

  DEBUG ((
    DEBUG_INFO,
    "MsdcImplLib: MSDC%u CLK_CFG_3=0x%x sel=%u source=%u.%03u MHz\n",
    Index,
    Reg,
    Sel,
    (UINT32)(Rate / 1000000),
    (UINT32)((Rate % 1000000) / 1000)
    ));
}

/**
  Gate or ungate the MSDC source clock (the topckgen mux gate).

  MsdcDxe calls this around every MSDC_CFG divisor update, which is what
  mainline does with host->src_clk_cg (the parent of the pericfg gate,
  i.e. msdc30_x_sel) in msdc_set_mclk [SD].

  @param[in] Index   Host index.
  @param[in] Enable  TRUE to ungate, FALSE to gate.
**/
VOID
SourceClockControl (
  UINT32 Index,
  BOOLEAN Enable)
{
  UINT32 GateBit;
  UINT32 Reg;

  GateBit = (Index == 0) ? CLK_CFG_3_MSDC30_0_GATE : CLK_CFG_3_MSDC30_1_GATE;

  Reg = MmioRead32 (MT6735_TOPCKGEN_BASE + CLK_CFG_3);
  if (Enable) {
    Reg &= ~GateBit;
  } else {
    Reg |= GateBit;
  }

  MmioWrite32 (MT6735_TOPCKGEN_BASE + CLK_CFG_3, Reg);
}

/**
  Enable or disable the bus and source clocks of one MSDC host.

  Enabling performs what mainline's msdc_ungate_clock does before
  msdc_init_hw [SD]: pericfg msdc30_x gate, the msdc30_x_sel mux gate and
  (host 0 only) the mainline "hclk" gate msdc50_0_sel.

  For host 1 (SD) the mux is also forced to msdcpll_d4 (index 2, 200 MHz),
  the LK default (MSDC30_CLKSRC_DEFAULT = MSDC30_CLKSRC_200MHZ) and the
  parent the V168 mainline DTS pins the SD controller to as well. msdcpll_d4
  is a fixed divider (only the MSDC and camtg muxes can select it) and the
  PLL itself is never reprogrammed here (reprogramming UNIVPLL is what broke
  USB on this board under Linux, see the Round 99b note in
  mt6735-v168-min.dts).

  @param[in] Index   Host index.
  @param[in] Enable  TRUE to enable the clocks, FALSE to disable them.
**/
VOID
ClockControl (
  UINT32 Index,
  BOOLEAN Enable)
{
  UINT32 GateBit;
  UINT32 PdnBit;
  UINT32 Reg;

  GateBit = (Index == 0) ? CLK_CFG_3_MSDC30_0_GATE : CLK_CFG_3_MSDC30_1_GATE;
  PdnBit  = (Index == 0) ? PERI_PDN0_MSDC30_0 : PERI_PDN0_MSDC30_1;

  if (Enable) {
    Reg = MmioRead32 (MT6735_TOPCKGEN_BASE + CLK_CFG_3);
    Reg &= ~GateBit;
    if (Index == 1) {
      Reg = (Reg & ~CLK_CFG_3_MSDC30_1_SEL) | (MSDC30_1_SEL_MSDCPLL_D4 << 8);
    }

    MmioWrite32 (MT6735_TOPCKGEN_BASE + CLK_CFG_3, Reg);

    if (Index == 0) {
      Reg = MmioRead32 (MT6735_TOPCKGEN_BASE + CLK_CFG_2);
      Reg &= ~CLK_CFG_2_MSDC50_0_GATE;
      MmioWrite32 (MT6735_TOPCKGEN_BASE + CLK_CFG_2, Reg);
    }

    MmioWrite32 (MT6735_PERICFG_BASE + PERI_PDN0_CLR, PdnBit);
  } else {
    MmioWrite32 (MT6735_PERICFG_BASE + PERI_PDN0_SET, PdnBit);

    Reg = MmioRead32 (MT6735_TOPCKGEN_BASE + CLK_CFG_3);
    Reg |= GateBit;
    MmioWrite32 (MT6735_TOPCKGEN_BASE + CLK_CFG_3, Reg);
  }
}

/**
  Set the pin-mux mode of one MT6735 GPIO.

  @param[in] Pin   GPIO number (0..203).
  @param[in] Mode  Mode value (0 = GPIO, 1..7 = alternate function).
**/
STATIC
VOID
MsdcSetPinMode (
  IN UINT32 Pin,
  IN UINT32 Mode)
{
  UINT32 Offset;
  UINT32 Shift;
  UINT32 Reg;

  Offset = GPIO_MODE_BASE + (Pin / GPIO_MODE_PINS_PER_REG) * GPIO_MODE_REG_STRIDE;
  if ((Pin % GPIO_MODE_PINS_PER_REG) < GPIO_MODE_LOW_HALF_PINS) {
    Shift = (Pin % GPIO_MODE_PINS_PER_REG) * GPIO_MODE_BITS;
  } else {
    Shift = GPIO_MODE_HIGH_HALF_SHIFT +
            ((Pin % GPIO_MODE_PINS_PER_REG) - GPIO_MODE_LOW_HALF_PINS) * GPIO_MODE_BITS;
  }

  Reg  = MmioRead32 (MT6735_PINCTRL_BASE + Offset);
  Reg &= ~((1 << GPIO_MODE_BITS) - 1) << Shift;
  Reg |= Mode << Shift;
  MmioWrite32 (MT6735_PINCTRL_BASE + Offset, Reg);
}

/**
  Route the MSDC pins of one host to the controller.

  @param[in] Index  Host index.
**/
VOID
InitGpio (
  UINT32 Index)
{
  UINT32 Pin;

  if (Index == 0) {
    // eMMC: CMD, DSL, CLK, DAT0-7, RSTB (mt6735.dtsi mmc0_pins_default)
    MsdcSetPinMode (MSDC0_GPIO_CMD, GPIO_MODE_MSDC);
    MsdcSetPinMode (MSDC0_GPIO_DSL, GPIO_MODE_MSDC);
    MsdcSetPinMode (MSDC0_GPIO_CLK, GPIO_MODE_MSDC);
    for (Pin = MSDC0_GPIO_DAT0; Pin <= MSDC0_GPIO_DAT7; Pin++) {
      MsdcSetPinMode (Pin, GPIO_MODE_MSDC);
    }

    MsdcSetPinMode (MSDC0_GPIO_RSTB, GPIO_MODE_MSDC);
  } else {
    // SD: CMD, CLK, DAT0-3 (mt6735.dtsi mmc1_pins_default)
    MsdcSetPinMode (MSDC1_GPIO_CMD, GPIO_MODE_MSDC);
    MsdcSetPinMode (MSDC1_GPIO_CLK, GPIO_MODE_MSDC);
    for (Pin = MSDC1_GPIO_DAT0; Pin <= MSDC1_GPIO_DAT3; Pin++) {
      MsdcSetPinMode (Pin, GPIO_MODE_MSDC);
    }
  }
}

/**
  Locate gMediaTekPmicProtocol on first use.

  Done lazily (and again whenever a previous attempt failed) so that this
  library does not depend on the DXE dispatch order of the PMIC driver.

  @retval EFI_SUCCESS  Protocol available, mPmic is valid.
  @retval Others       Protocol not installed yet.
**/
STATIC
EFI_STATUS
MsdcLocatePmic (
  VOID)
{
  EFI_STATUS Status;

  if (mPmic != NULL) {
    return EFI_SUCCESS;
  }

  Status = gBS->LocateProtocol (&gMediaTekPmicProtocolGuid, NULL, (VOID **)&mPmic);
  if (EFI_ERROR (Status)) {
    mPmic = NULL;
  }

  return Status;
}

/**
  Enable (or disable) the storage rails of one MSDC host.

  Host 0 (eMMC): VEMC 3.3 V, already on since LK (regulator-boot-on in
                 mt6328.dtsi); re-enabling is a harmless no-op.
  Host 1 (SD):   on V168 VMCH is the card VDD and VMC the I/O rail
                 (mt6735-v168-min.dts &mmc1, the opposite of the Doogee X5 Pro
                 reference board). MsdcDxe only runs default speed / high
                 speed at 3.3 V signalling, so both are set to 3.3 V. Order
                 follows the Linux mmc core: VDD (vmmc) first, then the I/O
                 rail (vqmmc) [DTS &mmc1, mt6328-regulator.c].

  @param[in] Index   Host index.
  @param[in] Enable  TRUE to turn the rails on, FALSE to turn them off.
**/
VOID
PowerControl (
  UINT32 Index,
  BOOLEAN Enable)
{
  EFI_STATUS Status;

  if (MsdcLocatePmic () != EFI_SUCCESS) {
    DEBUG ((DEBUG_ERROR, "MsdcImplLib: MT6328 PMIC protocol not found, storage rails left as-is\n"));
    return;
  }

  if (Index == 0) {
    Status = mPmic->RegulatorSetEnable (PMIC_REG_VEMC, Enable);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "MsdcImplLib: %a %a failed: %r\n", PMIC_REG_VEMC, Enable ? "on" : "off", Status));
    }

    return;
  }

  if (Enable) {
    Status = mPmic->RegulatorSetVoltage (PMIC_REG_VMCH, SD_IO_VOLTAGE_UV);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "MsdcImplLib: %a voltage failed: %r\n", PMIC_REG_VMCH, Status));
    }

    Status = mPmic->RegulatorSetVoltage (PMIC_REG_VMC, SD_IO_VOLTAGE_UV);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "MsdcImplLib: %a voltage failed: %r\n", PMIC_REG_VMC, Status));
    }
  }

  Status = mPmic->RegulatorSetEnable (PMIC_REG_VMCH, Enable);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "MsdcImplLib: %a %a failed: %r\n", PMIC_REG_VMCH, Enable ? "on" : "off", Status));
  }

  Status = mPmic->RegulatorSetEnable (PMIC_REG_VMC, Enable);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "MsdcImplLib: %a %a failed: %r\n", PMIC_REG_VMC, Enable ? "on" : "off", Status));
  }
}

/**
  Dump the clock-tree state the MSDC hosts inherit from LK.

  Pure DEBUG output; the values are what the on-device checks in RISKS.md
  compare against (MSDCPLL 800.8 MHz, UNIVPLL 1248 MHz, MAINPLL 1092 MHz).
**/
STATIC
VOID
MsdcLogClockTree (
  VOID)
{
  CONST CHAR8 *Name[4] = { "clk26m", "msdcpll", "mainpll", "univpll" };
  UINT32      Con0Ofs[4] = { 0, MSDCPLL_CON0, MAINPLL_CON0, UNIVPLL_CON0 };
  UINT32      Con1Ofs[4] = { 0, MSDCPLL_CON1, MAINPLL_CON1, UNIVPLL_CON1 };
  UINT64       Rate;
  UINT32       Pll;

  for (Pll = 0; Pll <= (UINT32)Mt6735PllUniv; Pll++) {
    Rate = MsdcGetPllRate ((MT6735_PLL)Pll);
    DEBUG ((
      DEBUG_INFO,
      "MsdcImplLib: %a = %u.%03u MHz (CON0=0x%x CON1=0x%x)\n",
      Name[Pll],
      (UINT32)(Rate / 1000000),
      (UINT32)((Rate % 1000000) / 1000),
      Pll != 0 ? MmioRead32 (MT6735_APMIXED_BASE + Con0Ofs[Pll]) : 0,
      Pll != 0 ? MmioRead32 (MT6735_APMIXED_BASE + Con1Ofs[Pll]) : 0
      ));
  }

  DEBUG ((
    DEBUG_INFO,
    "MsdcImplLib: CLK_CFG_2=0x%x CLK_CFG_3=0x%x PERI_PDN0_STA=0x%x GPIO_MODE17=0x%x GPIO_MODE18=0x%x GPIO_MODE19=0x%x\n",
    MmioRead32 (MT6735_TOPCKGEN_BASE + CLK_CFG_2),
    MmioRead32 (MT6735_TOPCKGEN_BASE + CLK_CFG_3),
    MmioRead32 (MT6735_PERICFG_BASE + PERI_PDN0_STA),
    MmioRead32 (MT6735_PINCTRL_BASE + GPIO_MODE_BASE + 16 * GPIO_MODE_REG_STRIDE),
    MmioRead32 (MT6735_PINCTRL_BASE + GPIO_MODE_BASE + 17 * GPIO_MODE_REG_STRIDE),
    MmioRead32 (MT6735_PINCTRL_BASE + GPIO_MODE_BASE + 18 * GPIO_MODE_REG_STRIDE)
    ));
}

/**
  Library constructor: look for the PMIC protocol and log the inherited clock
  tree. Nothing is programmed here; LK's clock and power setup is kept.
**/
EFI_STATUS
EFIAPI
MsdcLibConstructor (VOID)
{
  MsdcLogClockTree ();

  MsdcLocatePmic ();

  return EFI_SUCCESS;
}
