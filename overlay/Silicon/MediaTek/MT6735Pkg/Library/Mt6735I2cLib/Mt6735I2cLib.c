/** @file
  MT6735 (MT6735T, V168) I2C controller: programmed I/O, polled, no DMA, no
  interrupts.  Base library; needs IoLib, TimerLib, DebugLib and BaseLib only.

  Sources of every hard-coded fact below (linux = the local mainline tree):
    [I2C]     linux/drivers/i2c/busses/i2c-mt65xx.c
    [DTS]     linux/arch/arm64/boot/dts/mediatek/mt6735.dtsi
    [CLK-P]   linux/drivers/clk/mediatek/clk-mt6735-pericfg.c, clk-gate.c
    [PINCTL]  linux/drivers/pinctrl/mediatek/pinctrl-mt6735.c,
              pinctrl-mtk-mt6735.h
    [LK]      MT6735 LK platform/mt6735/mt_i2c.c (register facts only; the code
              here is written from scratch and carries no LK code)
    [VEND]    vendor MT6735 kernel 3.10 mach/i2c.h
              (I2C_CLK_WRAPPER_RATE = 13600 kHz), i2c/mt6735/mt_i2c.h
              (I2C_FIFO_SIZE = 8); MT6739 LK include/platform/mt_i2c.h
              (I2C_CLK_RATE = 13650 kHz) - copies in refs/

  MT6735 binding [DTS i2c0..i2c3]: compatible = "mediatek,mt6735-i2c",
  "mediatek,mt8173-i2c" -> mt8173_compat [I2C]: regs = mt_i2c_regs_v1,
  dcm = 1, auto_restart = 1, aux_len_reg = 1, timing_adjust = 0,
  ltiming_adjust = 0, dma_sync = 0, apdma_sync = 0.  Consequences:
    - TRANSFER_LEN_AUX (0x6c) is a real register and carries the read length
      of a write-read transaction;
    - only TIMING (0x20) and HS (0x48) carry the clock divider: the v1
      "extended" timing registers (CLOCK_DIV 0x70 ... SDA_TIMING 0x88) are
      never programmed because timing_adjust = 0.

  Clock: the "main" clock of every I2C node is its pericfg gate on axi_sel
  [DTS clocks = <&pericfg CLK_PERI_I2Cn>, CLK-P i2c0..i2c3 = PDN0 bits 23..26],
  and the controller divides it by the fixed clock-div = <16> [DTS].  LK
  inherits axi_sel = syspll_d5 = mainpll/5 = 1092/5 = 218.4 MHz from the
  preloader, so the divider input is 13.65 MHz - the value the vendor MT6735
  kernel (13600 kHz [VEND]) and the sibling MT6739 LK (13650 kHz [VEND]) use
  for the same maths.

  Access width: all controller registers are accessed as 32-bit words, exactly
  like LK does on this SoC [LK i2c_writel/i2c_readl].  The Linux driver uses
  16-bit accesses for the same registers and never touches DATA_PORT (DMA).
**/

#include <Uefi/UefiBaseType.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/Mt6735I2cLib.h>

//
// pericfg: clock gates [CLK-P peri_cg_regs, pericfg_gates; DTS pericfg@10002000].
// Writing a 1 to PDN0_CLR enables a gate, PDN0_SET disables it and PDN0_STA
// reads 1 while the gate is off [CLK-P mtk_clk_gate_ops_setclr].
//
#define MT6735_PERICFG_BASE  0x10002000
#define PERI_PDN0_SET        0x08
#define PERI_PDN0_CLR        0x10
#define PERI_PDN0_STA        0x18

//
// pin controller [DTS pio@10211000; PINCTL GPIO_DIR/GPIO_DOUT/GPIO_DIN and
// mt6735_pin_mode_range].  One direction / output / input bit per pin, one
// 3-bit mode field per pin, plain read-modify-write (no set/reset registers).
//
#define MT6735_PIO_BASE             0x10211000
#define PIO_DIR_BASE                0x000
#define PIO_DOUT_BASE               0x100
#define PIO_DIN_BASE                0x200
#define PIO_MODE_BASE               0x300
#define PIO_REG_STRIDE              0x10
#define PIO_MODE_PINS_PER_REG       10
#define PIO_MODE_BITS               3
#define PIO_MODE_MASK               0x7
#define PIO_GPIO_MODE               0
#define I2C_PIN_FUNCTION            1     // SDA0..SDA3 / SCL0..SCL3 are function 1

//
// I2C controller registers, mt_i2c_regs_v1 [I2C].
//
#define I2C_DATA_PORT         0x00
#define I2C_SLAVE_ADDR        0x04
#define I2C_INTR_MASK         0x08
#define I2C_INTR_STAT         0x0C
#define I2C_CONTROL           0x10
#define I2C_TRANSFER_LEN      0x14
#define I2C_TRANSAC_LEN       0x18
#define I2C_DELAY_LEN         0x1C
#define I2C_TIMING            0x20
#define I2C_START             0x24
#define I2C_EXT_CONF          0x28
#define I2C_FIFO_STAT         0x30
#define I2C_FIFO_ADDR_CLR     0x38
#define I2C_IO_CONFIG         0x40
#define I2C_HS                0x48
#define I2C_SOFTRESET         0x50
#define I2C_DCM_EN            0x54
#define I2C_TRANSFER_LEN_AUX  0x6C

//
// I2C register contents [I2C #defines; LK _i2c_write_reg / _i2c_deal_result].
//
#define I2C_TRANSAC_COMP             BIT0
#define I2C_ACKERR                   BIT1
#define I2C_HS_NACKERR               BIT2
#define I2C_ARB_LOST                 BIT3
#define I2C_RS_TRANSFER              BIT4
#define I2C_INTR_FLAGS               (I2C_TRANSAC_COMP | I2C_ACKERR | I2C_HS_NACKERR | I2C_ARB_LOST | I2C_RS_TRANSFER)
#define I2C_ERROR_FLAGS              (I2C_ACKERR | I2C_HS_NACKERR | I2C_ARB_LOST)
#define I2C_CONTROL_RS               BIT1
#define I2C_CONTROL_CLK_EXT_EN       BIT3
#define I2C_CONTROL_DIR_CHANGE       BIT4
#define I2C_CONTROL_ACKERR_DET_EN    BIT5
#define I2C_CONTROL_PIO              (I2C_CONTROL_CLK_EXT_EN | I2C_CONTROL_ACKERR_DET_EN)
#define I2C_TRANSAC_START            BIT0
#define I2C_FIFO_STAT_RX_COUNT_SHIFT 4
#define I2C_FIFO_STAT_RX_COUNT_MASK  0xF
#define I2C_ST_START_CON             0x8001   // EXT_CONF for <= 100 kHz
#define I2C_TIME_CLR_VALUE           0x0000   // HS: high-speed transaction off
#define I2C_SOFT_RST                 0x0001
#define I2C_FIFO_ADDR_CLR_VALUE      0x0001
#define I2C_IO_CONFIG_OPEN_DRAIN     0x0003
#define I2C_DCM_DISABLE              0x0000
#define I2C_DELAY_LEN_VALUE          0x0002
#define I2C_WRRD_TRANAC_NUM          2
#define I2C_SINGLE_TRANAC_NUM        1

#define I2C_MAX_SAMPLE_CNT_DIV       8
#define I2C_MAX_STEP_CNT_DIV         64

#define I2C_GATE_TIMEOUT_US          1000
#define I2C_TRANSFER_TIMEOUT_US      50000
#define I2C_RECOVERY_CLOCKS          9

typedef struct {
  UINTN   Base;          ///< controller base address
  UINT8   ClockGateBit;  ///< pericfg PDN0 bit of the controller clock
  UINT8   SdaPin;        ///< GPIO number of the SDA pin
  UINT8   SclPin;        ///< GPIO number of the SCL pin
} MT6735_I2C_CONTROLLER;

// [DTS i2c0..i2c3 nodes, i2cN_default pin groups; CLK-P pericfg_gates]
STATIC CONST MT6735_I2C_CONTROLLER  mControllers[] = {
  { MT6735_I2C0_BASE, 23, 47, 48 },
  { MT6735_I2C1_BASE, 24, 49, 50 },
  { MT6735_I2C2_BASE, 25, 51, 52 },
  { MT6735_I2C3_BASE, 26, 53, 54 },
};

typedef struct {
  BOOLEAN  Initialised;  ///< Mt6735I2cInit() succeeded
  UINT16   TimingReg;    ///< last value written to I2C_TIMING
} MT6735_I2C_STATE;

// One entry per mControllers[] entry.  Boot-time library: callers are expected
// to run single-threaded (UEFI boot services phase), so no locking.
STATIC MT6735_I2C_STATE  mState[ARRAY_SIZE (mControllers)];

#define I2C_DIV_ROUND_UP(Dividend, Divisor)  (((Dividend) + (Divisor) - 1) / (Divisor))

/**
  Look up the controller description of a base address.

  @param[in] ControllerBase  Controller base address.

  @return  The description, or NULL if the address is not an MT6735 I2C controller.
**/
STATIC
CONST MT6735_I2C_CONTROLLER *
ControllerLookup (
  IN UINTN  ControllerBase
  )
{
  UINTN  Index;

  for (Index = 0; Index < ARRAY_SIZE (mControllers); Index++) {
    if (mControllers[Index].Base == ControllerBase) {
      return &mControllers[Index];
    }
  }

  return NULL;
}

/**
  Tell whether a timeout measured from a performance counter snapshot has run out.

  @param[in] Start      GetPerformanceCounter() value taken when waiting began.
  @param[in] TimeoutUs  Timeout in microseconds.

  @retval TRUE   At least TimeoutUs microseconds have passed.
  @retval FALSE  Still within the timeout.
**/
STATIC
BOOLEAN
TimedOut (
  IN UINT64  Start,
  IN UINT64  TimeoutUs
  )
{
  return GetTimeInNanoSecond (GetPerformanceCounter () - Start) >= TimeoutUs * 1000;
}

/**
  Compute the register offset and the bit position of the mode field of a pin.

  Mode fields are 3 bits wide and packed 10 per 0x10-spaced register starting
  at 0x300: pins 0-4 in bits 0-14 of the low half, pins 5-9 in bits 16-30 of
  the high half [PINCTL GPIO_MODE1..21, mt6735_pin_mode_range].

  @param[in]  Pin     GPIO number.
  @param[out] Offset  Register offset from MT6735_PIO_BASE.
  @param[out] Shift   Bit position of the 3-bit field.
**/
STATIC
VOID
PinModeField (
  IN UINT8    Pin,
  OUT UINTN   *Offset,
  OUT UINT32  *Shift
  )
{
  UINT32  Position;

  Position = Pin % PIO_MODE_PINS_PER_REG;
  *Offset  = PIO_MODE_BASE + (Pin / PIO_MODE_PINS_PER_REG) * PIO_REG_STRIDE;
  if (Position < PIO_MODE_PINS_PER_REG / 2) {
    *Shift = Position * PIO_MODE_BITS;
  } else {
    *Shift = 16 + (Position - PIO_MODE_PINS_PER_REG / 2) * PIO_MODE_BITS;
  }
}

/**
  Select the function (mode) of a pin without touching the other pins of the
  same register.

  @param[in] Pin   GPIO number.
  @param[in] Mode  Function number, 0 = GPIO.
**/
STATIC
VOID
PinSetMode (
  IN UINT8  Pin,
  IN UINT8  Mode
  )
{
  UINTN    Offset;
  UINT32   Shift;
  UINT32   Value;

  PinModeField (Pin, &Offset, &Shift);
  Value = MmioRead32 (MT6735_PIO_BASE + Offset);
  Value &= ~(PIO_MODE_MASK << Shift);
  Value |= (UINT32)Mode << Shift;
  MmioWrite32 (MT6735_PIO_BASE + Offset, Value);
}

/**
  Register offset (from MT6735_PIO_BASE) of the 32-bit direction / data word
  that holds a pin: one bit per pin, 32 pins per 0x10-spaced register
  [PINCTL mt6735_pin_dir_range: PIN_FIELD(0, 203, GPIO_DIR, 0x10, 0, 1)].

  @param[in] BankBase  PIO_DIR_BASE, PIO_DOUT_BASE or PIO_DIN_BASE.
  @param[in] Pin       GPIO number.
**/
STATIC
UINTN
PinDataOffset (
  IN UINTN  BankBase,
  IN UINT8  Pin
  )
{
  return BankBase + (Pin / 32) * PIO_REG_STRIDE;
}

/**
  Read the input level of a pin.

  @param[in] Pin  GPIO number.

  @return  1 when the pad is high, 0 when it is low.
**/
STATIC
UINT32
PinRead (
  IN UINT8  Pin
  )
{
  return (MmioRead32 (MT6735_PIO_BASE + PinDataOffset (PIO_DIN_BASE, Pin)) >> (Pin % 32)) & 0x1;
}

/**
  Set the output data bit of a pin.  The bit only drives the pad while the pin
  is in GPIO mode with its direction bit set to output.

  @param[in] Pin    GPIO number.
  @param[in] Value  0 or 1.
**/
STATIC
VOID
PinWrite (
  IN UINT8   Pin,
  IN UINT32  Value
  )
{
  UINTN   Offset;
  UINT32  Mask;
  UINT32  Reg;

  Offset = PinDataOffset (PIO_DOUT_BASE, Pin);
  Mask   = 1u << (Pin % 32);
  Reg    = MmioRead32 (MT6735_PIO_BASE + Offset);
  Reg    = (Reg & ~Mask) | (Value ? Mask : 0);
  MmioWrite32 (MT6735_PIO_BASE + Offset, Reg);
}

/**
  Set the direction bit of a pin.

  @param[in] Pin     GPIO number.
  @param[in] Output  TRUE for output, FALSE for input.
**/
STATIC
VOID
PinSetDirection (
  IN UINT8    Pin,
  IN BOOLEAN  Output
  )
{
  UINTN   Offset;
  UINT32  Mask;
  UINT32  Reg;

  Offset = PinDataOffset (PIO_DIR_BASE, Pin);
  Mask   = 1u << (Pin % 32);
  Reg    = MmioRead32 (MT6735_PIO_BASE + Offset);
  Reg    = (Reg & ~Mask) | (Output ? Mask : 0);
  MmioWrite32 (MT6735_PIO_BASE + Offset, Reg);
}

/**
  Release a bus whose SDA is held low by a slave: give the slave up to nine SCL
  pulses (in GPIO mode) so that it finishes its byte and lets SDA go.  This is
  the standard I2C bus-clear procedure; it is best effort and never fails the
  caller - a bus that is still stuck will show up as a transfer timeout later.
  SDA is read through the pin's DIN bit, which mirrors the pad level in any
  pin mode.

  @param[in] Controller  Controller description (for its pins).
**/
STATIC
VOID
BusRecover (
  IN CONST MT6735_I2C_CONTROLLER  *Controller
  )
{
  UINTN    SclDirOffset;
  UINT32   SclDirBackup;
  UINTN    Clock;
  BOOLEAN  Released;

  if (PinRead (Controller->SdaPin) != 0) {
    return;
  }

  DEBUG ((DEBUG_WARN, "Mt6735I2c: I2C@%x SDA (GPIO%u) is low, clearing the bus\n",
          Controller->Base, (UINTN)Controller->SdaPin));

  // Only SCL becomes a GPIO output; its direction word is restored afterwards.
  // SDA stays in I2C mode and is only observed through its input bit.
  SclDirOffset = PinDataOffset (PIO_DIR_BASE, Controller->SclPin);
  SclDirBackup = MmioRead32 (MT6735_PIO_BASE + SclDirOffset);

  // Pre-load a high level before the pin becomes an output, so SCL never glitches low.
  PinWrite (Controller->SclPin, 1);
  PinSetMode (Controller->SclPin, PIO_GPIO_MODE);
  PinSetDirection (Controller->SclPin, TRUE);

  Released = FALSE;
  for (Clock = 0; Clock < I2C_RECOVERY_CLOCKS && !Released; Clock++) {
    PinWrite (Controller->SclPin, 0);
    MicroSecondDelay (5);
    PinWrite (Controller->SclPin, 1);
    MicroSecondDelay (5);
    Released = PinRead (Controller->SdaPin) != 0;
  }

  MmioWrite32 (MT6735_PIO_BASE + SclDirOffset, SclDirBackup);
  PinSetMode (Controller->SclPin, I2C_PIN_FUNCTION);

  DEBUG ((Released ? DEBUG_INFO : DEBUG_WARN,
          "Mt6735I2c: I2C@%x bus clear %s\n", Controller->Base, Released ? L"done" : L"failed (SDA still low)"));
}

/**
  Turn on the pericfg clock gate of a controller and wait for its status bit.

  @param[in] GateBit  PDN0 bit of the gate.

  @retval EFI_SUCCESS  The clock is on.
  @retval EFI_TIMEOUT  The status bit did not clear within I2C_GATE_TIMEOUT_US.
**/
STATIC
EFI_STATUS
EnableClock (
  IN UINT8  GateBit
  )
{
  UINT32  Mask;
  UINT64  Start;

  Mask = 1u << GateBit;
  MmioWrite32 (MT6735_PERICFG_BASE + PERI_PDN0_CLR, Mask);
  Start = GetPerformanceCounter ();
  while ((MmioRead32 (MT6735_PERICFG_BASE + PERI_PDN0_STA) & Mask) != 0) {
    if (TimedOut (Start, I2C_GATE_TIMEOUT_US)) {
      return EFI_TIMEOUT;
    }
  }

  return EFI_SUCCESS;
}

/**
  Derive the I2C_TIMING value for MT6735_I2C_TARGET_SCLK_HZ from the module clock.

  Hardware [I2C mtk_i2c_calculate_speed, comment "i2c_bus_freq =
  parent_clk / (clock_div * 2 * sample_cnt * step_cnt)"]: with clock_div = 1,
  SCL = ModuleClockHz / (2 * sample_cnt * step_cnt), 1 <= sample_cnt <= 8,
  1 <= step_cnt <= 64, and the register holds both counts minus one
  (timing_reg = (l_sample_cnt << 8) | l_step_cnt).  The search picks the pair
  with the smallest product that still keeps SCL at or below the target,
  exactly like the Linux driver does for mt8173_compat (timing_adjust = 0).

  @param[in]  ModuleClockHz  Clock entering the divider.
  @param[out] TimingReg      Value for I2C_TIMING.

  @retval EFI_SUCCESS            TimingReg is valid.
  @retval EFI_INVALID_PARAMETER  ModuleClockHz is 0.
  @retval EFI_UNSUPPORTED        No pair divides the clock to 100 kHz or below.
**/
STATIC
EFI_STATUS
CalculateTiming (
  IN UINTN   ModuleClockHz,
  OUT UINT16 *TimingReg
  )
{
  UINT64  OptDiv;
  UINT64  BestMul;
  UINT64  Mul;
  UINT32  SampleCnt;
  UINT32  StepCnt;
  UINT32  BestSample;
  UINT32  BestStep;

  if (ModuleClockHz == 0) {
    return EFI_INVALID_PARAMETER;
  }

  // Smallest sample_cnt * step_cnt that keeps SCL <= target: SCL = clk / (2 * s * p).
  OptDiv     = I2C_DIV_ROUND_UP ((UINT64)ModuleClockHz >> 1, MT6735_I2C_TARGET_SCLK_HZ);
  BestMul    = (UINT64)I2C_MAX_SAMPLE_CNT_DIV * I2C_MAX_STEP_CNT_DIV;
  BestSample = 0;
  BestStep   = 0;
  for (SampleCnt = 1; SampleCnt <= I2C_MAX_SAMPLE_CNT_DIV; SampleCnt++) {
    StepCnt = (UINT32)I2C_DIV_ROUND_UP (OptDiv, SampleCnt);
    if (StepCnt > I2C_MAX_STEP_CNT_DIV) {
      continue;
    }

    Mul = (UINT64)StepCnt * SampleCnt;
    if (Mul < BestMul) {
      BestMul    = Mul;
      BestSample = SampleCnt;
      BestStep   = StepCnt;
      if (Mul == OptDiv) {
        break;
      }
    }
  }

  if (BestSample == 0) {
    return EFI_UNSUPPORTED;
  }

  // Even the largest divider leaves SCL above the target: cannot slow down enough.
  if (ModuleClockHz / (2 * BestSample * BestStep) > MT6735_I2C_TARGET_SCLK_HZ) {
    return EFI_UNSUPPORTED;
  }

  *TimingReg = (UINT16)(((BestSample - 1) << 8) | (BestStep - 1));
  return EFI_SUCCESS;
}

/**
  Program a controller for PIO transfers at 100 kHz.

  Same register sequence as mtk_i2c_init_hw() [I2C], minus everything DMA
  related: the APDMA block is neither reset nor enabled because this driver
  never programs it.

  @param[in] ControllerBase  Controller base address.
  @param[in] TimingReg       Value for I2C_TIMING from CalculateTiming().
**/
STATIC
VOID
ProgramController (
  IN UINTN   ControllerBase,
  IN UINT16  TimingReg
  )
{
  UINT32  IntrMask;

  // Stop anything in flight and drop latched status (INTR_STAT is write-1-to-clear).
  MmioWrite32 (ControllerBase + I2C_START, 0);
  MmioWrite32 (ControllerBase + I2C_INTR_STAT, MmioRead32 (ControllerBase + I2C_INTR_STAT));
  MmioWrite32 (ControllerBase + I2C_SOFTRESET, I2C_SOFT_RST);

  MmioWrite32 (ControllerBase + I2C_IO_CONFIG, I2C_IO_CONFIG_OPEN_DRAIN);
  MmioWrite32 (ControllerBase + I2C_DCM_EN, I2C_DCM_DISABLE);
  MmioWrite32 (ControllerBase + I2C_TIMING, TimingReg);
  MmioWrite32 (ControllerBase + I2C_HS, I2C_TIME_CLR_VALUE);
  MmioWrite32 (ControllerBase + I2C_EXT_CONF, I2C_ST_START_CON);
  // No I2C_CONTROL_DMA_EN: bytes move through the FIFO (LK PIO control value).
  MmioWrite32 (ControllerBase + I2C_CONTROL, I2C_CONTROL_PIO);
  MmioWrite32 (ControllerBase + I2C_DELAY_LEN, I2C_DELAY_LEN_VALUE);

  // This driver polls INTR_STAT, so keep the controller's interrupt sources masked
  // (LK poll mode does the same); the status bits are set regardless of the mask.
  IntrMask = MmioRead32 (ControllerBase + I2C_INTR_MASK);
  MmioWrite32 (ControllerBase + I2C_INTR_MASK, IntrMask & ~I2C_INTR_FLAGS);
}

/**
  Run one transaction; the controller must already be programmed.

  @param[in]  Controller      Controller description.
  @param[in]  SlaveAddress7   7-bit slave address.
  @param[in]  WriteBuffer     Bytes to send, may be NULL when WriteSize is 0.
  @param[in]  WriteSize       Bytes to send.
  @param[out] ReadBuffer      Where received bytes go, may be NULL when ReadSize is 0.
  @param[in]  ReadSize        Bytes to receive.

  @retval EFI_SUCCESS       Transaction finished and all bytes arrived.
  @retval EFI_DEVICE_ERROR  ACK error, NACK error, arbitration lost, or a short read.
  @retval EFI_TIMEOUT       The controller did not signal completion in time.
**/
STATIC
EFI_STATUS
RunTransaction (
  IN CONST MT6735_I2C_CONTROLLER  *Controller,
  IN UINT8                        SlaveAddress7,
  IN CONST UINT8                  *WriteBuffer,
  IN UINTN                        WriteSize,
  OUT UINT8                       *ReadBuffer,
  IN UINTN                        ReadSize
  )
{
  EFI_STATUS  Status;
  UINTN       Base;
  UINTN       Index;
  UINT32      Control;
  UINT32      IntrStat;
  UINT32      RxCount;
  UINT64      Start;
  BOOLEAN     Combined;
  BOOLEAN     IsRead;

  Base     = Controller->Base;
  Combined = (WriteSize > 0) && (ReadSize > 0);
  IsRead   = (WriteSize == 0);

  // CONTROL: CLK_EXT_EN + ACKERR_DET_EN always; a write-read transaction also needs
  // DIR_CHANGE (write then read inside one transaction) and RS (repeated start instead
  // of a stop between the two halves) [I2C mtk_i2c_do_transfer, op == I2C_MASTER_WRRD].
  Control = I2C_CONTROL_PIO;
  if (Combined) {
    Control |= I2C_CONTROL_DIR_CHANGE | I2C_CONTROL_RS;
  }
  MmioWrite32 (Base + I2C_CONTROL, Control);

  // SLAVE_ADDR holds the 8-bit address.  A pure read uses the read address; a write
  // and a write-read start with the write address and the controller itself sends the
  // read address after the repeated start [I2C i2c_8bit_addr_from_msg(msgs); LK
  // _i2c_write_reg].
  MmioWrite32 (Base + I2C_SLAVE_ADDR, ((UINT32)SlaveAddress7 << 1) | (IsRead ? 1u : 0u));

  // Fresh status, fresh FIFO pointers, interrupts stay masked.
  MmioWrite32 (Base + I2C_INTR_STAT, I2C_INTR_FLAGS);
  MmioWrite32 (Base + I2C_FIFO_ADDR_CLR, I2C_FIFO_ADDR_CLR_VALUE);
  MmioWrite32 (Base + I2C_INTR_MASK, MmioRead32 (Base + I2C_INTR_MASK) & ~I2C_INTR_FLAGS);

  if (Combined) {
    // aux_len_reg = 1 on MT6735: write length in TRANSFER_LEN, read length in the
    // auxiliary register, two transactions in one go [I2C mtk_i2c_do_transfer].
    MmioWrite32 (Base + I2C_TRANSFER_LEN, (UINT32)WriteSize);
    MmioWrite32 (Base + I2C_TRANSFER_LEN_AUX, (UINT32)ReadSize);
    MmioWrite32 (Base + I2C_TRANSAC_LEN, I2C_WRRD_TRANAC_NUM);
  } else {
    MmioWrite32 (Base + I2C_TRANSFER_LEN, (UINT32)(IsRead ? ReadSize : WriteSize));
    MmioWrite32 (Base + I2C_TRANSAC_LEN, I2C_SINGLE_TRANAC_NUM);
  }

  if (!IsRead) {
    for (Index = 0; Index < WriteSize; Index++) {
      MmioWrite32 (Base + I2C_DATA_PORT, WriteBuffer[Index]);
    }
  }

  // All registers are prepared; make the stores visible, then start [LK "All
  // register must be prepared before setting the start bit"].
  MemoryFence ();
  MmioWrite32 (Base + I2C_START, I2C_TRANSAC_START);

  // Poll the status register.  An acknowledge error is reported as soon as it
  // shows up (the controller raises TRANSAC_COMP right after it) [I2C mtk_i2c_irq].
  Status = EFI_TIMEOUT;
  Start  = GetPerformanceCounter ();
  for (;;) {
    IntrStat = MmioRead32 (Base + I2C_INTR_STAT) & I2C_INTR_FLAGS;
    if ((IntrStat & I2C_ERROR_FLAGS) != 0) {
      Status = EFI_DEVICE_ERROR;
      break;
    }
    if ((IntrStat & I2C_TRANSAC_COMP) != 0) {
      Status = EFI_SUCCESS;
      break;
    }
    if (TimedOut (Start, I2C_TRANSFER_TIMEOUT_US)) {
      break;
    }
  }

  // Always drop the latched status before leaving (write-1-to-clear).
  MmioWrite32 (Base + I2C_INTR_STAT, I2C_INTR_FLAGS);

  if (Status == EFI_DEVICE_ERROR) {
    DEBUG ((DEBUG_WARN, "Mt6735I2c: I2C@%x addr 0x%02x INTR_STAT=0x%02x (%a)\n",
            Base, (UINTN)SlaveAddress7, (UINTN)(IntrStat & I2C_ERROR_FLAGS),
            (IntrStat & (I2C_ACKERR | I2C_HS_NACKERR)) != 0 ? "no acknowledge" : "arbitration lost"));
    return Status;
  }
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "Mt6735I2c: I2C@%x addr 0x%02x timed out (w%u r%u)\n",
            Base, (UINTN)SlaveAddress7, WriteSize, ReadSize));
    return Status;
  }

  if (ReadSize > 0) {
    // FIFO_STAT[7:4] counts the received bytes; they are popped from DATA_PORT
    // [LK _i2c_deal_result].
    RxCount = (MmioRead32 (Base + I2C_FIFO_STAT) >> I2C_FIFO_STAT_RX_COUNT_SHIFT) & I2C_FIFO_STAT_RX_COUNT_MASK;
    if (RxCount < ReadSize) {
      DEBUG ((DEBUG_WARN, "Mt6735I2c: I2C@%x addr 0x%02x short read: %u of %u bytes\n",
              Base, (UINTN)SlaveAddress7, (UINTN)RxCount, ReadSize));
      return EFI_DEVICE_ERROR;
    }
    for (Index = 0; Index < ReadSize; Index++) {
      ReadBuffer[Index] = (UINT8)MmioRead32 (Base + I2C_DATA_PORT);
    }
  }

  return Status;
}

EFI_STATUS
Mt6735I2cInit (
  IN UINTN  ControllerBase,
  IN UINTN  BusClockHz
  )
{
  CONST MT6735_I2C_CONTROLLER  *Controller;
  MT6735_I2C_STATE             *State;
  EFI_STATUS                   Status;
  UINT16                       TimingReg;
  UINT32                       SampleCnt;
  UINT32                       StepCnt;

  Controller = ControllerLookup (ControllerBase);
  if (Controller == NULL) {
    return EFI_UNSUPPORTED;
  }
  State = &mState[Controller - mControllers];

  Status = CalculateTiming (BusClockHz, &TimingReg);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = EnableClock (Controller->ClockGateBit);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Mt6735I2c: I2C@%x clock gate %u did not turn on\n",
            ControllerBase, (UINTN)Controller->ClockGateBit));
    return Status;
  }

  // SCL and SDA to their I2C function.  Nothing else about the pins is changed:
  // the Linux i2cN_default pin group sets pinmux only [DTS], so the pull-up,
  // drive strength and direction LK left behind are what the kernel runs with too.
  PinSetMode (Controller->SclPin, I2C_PIN_FUNCTION);
  PinSetMode (Controller->SdaPin, I2C_PIN_FUNCTION);

  BusRecover (Controller);
  ProgramController (ControllerBase, TimingReg);

  State->TimingReg   = TimingReg;
  State->Initialised = TRUE;

  SampleCnt = ((TimingReg >> 8) & 0xFF) + 1;
  StepCnt   = (TimingReg & 0xFF) + 1;
  DEBUG ((DEBUG_INFO, "Mt6735I2c: I2C@%x clock %u Hz, TIMING=0x%04x -> SCL %u Hz\n",
          ControllerBase, BusClockHz, (UINTN)TimingReg,
          BusClockHz / (2 * SampleCnt * StepCnt)));

  return EFI_SUCCESS;
}

EFI_STATUS
Mt6735I2cWriteRead (
  IN UINTN       ControllerBase,
  IN UINT8       SlaveAddress7,
  IN CONST UINT8 *WriteBuffer OPTIONAL,
  IN UINTN       WriteSize,
  OUT UINT8      *ReadBuffer OPTIONAL,
  IN UINTN       ReadSize
  )
{
  CONST MT6735_I2C_CONTROLLER  *Controller;
  MT6735_I2C_STATE             *State;
  EFI_STATUS                   Status;

  Controller = ControllerLookup (ControllerBase);
  if (Controller == NULL) {
    return EFI_UNSUPPORTED;
  }
  State = &mState[Controller - mControllers];
  if (!State->Initialised) {
    return EFI_NOT_READY;
  }

  if ((SlaveAddress7 > 0x7F) ||
      (WriteSize == 0 && ReadSize == 0) ||
      (WriteSize > MT6735_I2C_PIO_MAX_BYTES) ||
      (ReadSize > MT6735_I2C_PIO_MAX_BYTES) ||
      (WriteSize > 0 && WriteBuffer == NULL) ||
      (ReadSize > 0 && ReadBuffer == NULL))
  {
    return EFI_INVALID_PARAMETER;
  }

  Status = RunTransaction (Controller, SlaveAddress7, WriteBuffer, WriteSize, ReadBuffer, ReadSize);
  if (EFI_ERROR (Status)) {
    // Leave a known-good controller behind: LK's error path (soft reset, clear the
    // address, the status and the FIFO) followed by the full register programming
    // the Linux driver repeats after a failed transfer [I2C mtk_i2c_init_hw].
    MmioWrite32 (ControllerBase + I2C_SOFTRESET, I2C_SOFT_RST);
    MmioWrite32 (ControllerBase + I2C_SLAVE_ADDR, 0);
    MmioWrite32 (ControllerBase + I2C_INTR_STAT, I2C_INTR_FLAGS);
    MmioWrite32 (ControllerBase + I2C_FIFO_ADDR_CLR, I2C_FIFO_ADDR_CLR_VALUE);
    ProgramController (ControllerBase, State->TimingReg);
  }

  return Status;
}
