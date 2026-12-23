/** @file
  ON Semiconductor NCP1854 charger on V168 (MT6735T): OTG 5 V boost on/off.

  The V168 charges through an external NCP1854 that hangs on I2C1 at 7-bit
  address 0x36 [DTS charger@36]; the charger is programmed entirely over I2C.
  This library only switches the reverse boost that feeds the USB port in host
  mode ("ncp1854_otg", regulator "usb_otg_vbus" [DTS]).  It never touches the
  charge voltage / current / input limit registers, so everything LK and the
  vendor firmware configured stays as it is.

  Sources of every hard-coded fact below (linux = the local mainline tree):
    [NCP]    linux/drivers/power/supply/ncp1854_charger.c
    [DTS]    linux/arch/arm64/boot/dts/mediatek/mt6735-v168-min.dts
    [LK]     MT6735 LK platform/mt6735/ncp1854.c (register facts only; the code
             here is written from scratch)
    [CLK-T]  linux/drivers/clk/mediatek/clk-mt6735-topckgen.c
    [PREL]   MT6735 preloader pll.c (CLK_CFG_0 golden value)

  CTRL1 (0x01) [NCP register map]: REG_RST[7] CHG_EN[6] OTG_EN[5] FCTRY_MOD[4]
  TJ_WARN_OPT[3] JEITA_OPT[2] TCHG_RST[1] INT_MASK[0].
  STATUS (0x00): STATE[7:4] BATFET[3] STATINT[1] FAULTINT[0]; STATE 0xc = otg
  setup, 0xd = otg unconfigured, 0xe = otg configured, 0xf = otg fault.

  REG_RST reads back as 1 and writing 1 to it resets every register
  [LK ncp1854_config_interface: "RESET bit read returs 1, so clear it"], so the
  read-modify-write here always writes that bit as 0.  Nothing else has to be
  programmed for the boost: the Linux driver's regulator callbacks only change
  these two CTRL1 bits [NCP ncp1854_otg_enable / ncp1854_otg_disable]; there
  is no separate boost current-limit or enable-order register in the 0x00-0x12
  map, the only ordering rule is "charging off, then boost on".
**/

#include <Uefi/UefiBaseType.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/Mt6735I2cLib.h>
#include <Library/Ncp1854Lib.h>
#include <Library/TimerLib.h>

#define NCP1854_REG_STATUS          0x00
#define NCP1854_REG_CTRL1           0x01
#define NCP1854_CTRL1_REG_RST       BIT7
#define NCP1854_CTRL1_CHG_EN        BIT6
#define NCP1854_CTRL1_OTG_EN        BIT5
#define NCP1854_CTRL1_OTG_MASK      (NCP1854_CTRL1_CHG_EN | NCP1854_CTRL1_OTG_EN)
#define NCP1854_STATUS_STATE_SHIFT  4
#define NCP1854_STATUS_STATE_MASK   0xF
#define NCP1854_STATE_OTG_SETUP     0x0C
#define NCP1854_STATE_OTG_UNCONF    0x0D
#define NCP1854_STATE_OTG_CONF      0x0E
#define NCP1854_STATE_OTG_FAULT     0x0F

// The boost settles within a few milliseconds; 100 ms leaves room for a slow state machine.
#define NCP1854_OTG_SETTLE_TIMEOUT_MS  100

// Clock of the I2C controller: pericfg gate on axi_sel, divided by the I2C nodes' fixed clock-div = <16> [DTS].
#define MT6735_TOPCKGEN_BASE   0x10210000
#define CLK_CFG_0              0x00
#define CLK_CFG_0_AXI_SEL_MASK 0x7
#define MT6735_MAINPLL_HZ      1092000000
#define MT6735_I2C_CLOCK_DIV   16

STATIC BOOLEAN  mNcp1854Ready = FALSE;

/**
  Read one charger register: write its address, then a repeated start and one
  byte read (one combined transaction).

  @param[in]  Reg    Register address.
  @param[out] Value  Register content.

  @return  Status of Mt6735I2cWriteRead().
**/
STATIC
EFI_STATUS
Ncp1854ReadRegister (
  IN UINT8   Reg,
  OUT UINT8  *Value
  )
{
  return Mt6735I2cWriteRead (MT6735_I2C1_BASE, NCP1854_I2C_ADDRESS, &Reg, 1, Value, 1);
}

/**
  Write CTRL1 in one two-byte transaction (register address + value).

  @param[in] Value  New register content.

  @return  Status of Mt6735I2cWriteRead().
**/
STATIC
EFI_STATUS
Ncp1854WriteCtrl1 (
  IN UINT8  Value
  )
{
  UINT8  Buffer[2];

  Buffer[0] = NCP1854_REG_CTRL1;
  Buffer[1] = Value;
  return Mt6735I2cWriteRead (MT6735_I2C1_BASE, NCP1854_I2C_ADDRESS, Buffer, 2, NULL, 0);
}

/**
  Change some bits of CTRL1, keep the others, never write REG_RST, and check
  the result by reading the register back.

  @param[in] Mask   Bits to change (a subset of NCP1854_CTRL1_OTG_MASK).
  @param[in] Value  New value of those bits.

  @retval EFI_SUCCESS       The bits read back as written.
  @retval EFI_DEVICE_ERROR  The bits did not read back as written.
  @return                   Errors from the I2C transfer.
**/
STATIC
EFI_STATUS
Ncp1854UpdateCtrl1 (
  IN UINT8  Mask,
  IN UINT8  Value
  )
{
  EFI_STATUS  Status;
  UINT8       Ctrl1;
  UINT8       NewValue;
  UINT8       Check;

  Status = Ncp1854ReadRegister (NCP1854_REG_CTRL1, &Ctrl1);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  NewValue  = (UINT8)((Ctrl1 & ~Mask) | (Value & Mask));
  NewValue &= (UINT8)~NCP1854_CTRL1_REG_RST;
  Status    = Ncp1854WriteCtrl1 (NewValue);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Ncp1854ReadRegister (NCP1854_REG_CTRL1, &Check);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((Check & Mask) != (NewValue & Mask)) {
    DEBUG ((DEBUG_ERROR, "Ncp1854: CTRL1 write 0x%02x read back 0x%02x (mask 0x%02x)\n",
            (UINTN)NewValue, (UINTN)Check, (UINTN)Mask));
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

/**
  Work out the clock that enters the divider of I2C1, as LK leaves it.

  The I2C1 "main" clock is the pericfg gate on axi_sel [DTS i2c1 clocks],
  axi_sel is selected by CLK_CFG_0[2:0] [CLK-T axi_sel_parents, MUX at shift 0
  width 3] and the controller divides it by the fixed clock-div = <16> [DTS].
  The parent rates follow the mainpll = 1092 MHz golden value [PREL
  MAINPLL_CON1 = 0x800A8000, "1092MHz"] and the LK divider chain
  (syspll_d5 = mainpll/5, syspll1_d2 = mainpll/4, syspll1_d4 = mainpll/8,
  univpll = 1248 MHz).  An unknown selection falls back to the preloader default
  (CLK_CFG_0 = 0x01000002 -> axi = syspll_d5, 218.4 MHz / 16 = 13.65 MHz).

  @return  Module clock in Hz.
**/
STATIC
UINTN
Ncp1854I2cClock (
  VOID
  )
{
  UINT32  AxSel;
  UINTN   AxiHz;

  AxSel = MmioRead32 (MT6735_TOPCKGEN_BASE + CLK_CFG_0) & CLK_CFG_0_AXI_SEL_MASK;
  switch (AxSel) {
    case 0:
      AxiHz = 26000000;
      break;
    case 1:
      AxiHz = MT6735_MAINPLL_HZ / 4;
      break;
    case 2:
      AxiHz = MT6735_MAINPLL_HZ / 5;
      break;
    case 3:
      AxiHz = MT6735_MAINPLL_HZ / 8;
      break;
    case 4:
      AxiHz = 1248000000 / 5;
      break;
    case 5:
      AxiHz = 1248000000 / 6;
      break;
    default:
      AxiHz = MT6735_MAINPLL_HZ / 5;
      break;
  }

  DEBUG ((DEBUG_INFO, "Ncp1854: axi_sel=%u, I2C1 module clock %u Hz\n",
          (UINTN)AxSel, AxiHz / MT6735_I2C_CLOCK_DIV));
  return AxiHz / MT6735_I2C_CLOCK_DIV;
}

/**
  Bring I2C1 up on the first call.

  @retval EFI_SUCCESS  I2C1 is initialised.
  @return              Errors from Mt6735I2cInit().
**/
STATIC
EFI_STATUS
Ncp1854EnsureReady (
  VOID
  )
{
  EFI_STATUS  Status;

  if (!mNcp1854Ready) {
    Status = Mt6735I2cInit (MT6735_I2C1_BASE, Ncp1854I2cClock ());
    if (EFI_ERROR (Status)) {
      return Status;
    }

    mNcp1854Ready = TRUE;
  }

  return EFI_SUCCESS;
}

/**
  Wait until the charger's state machine reports an OTG state.

  @retval EFI_SUCCESS       OTG setup / unconfigured / configured reached.
  @retval EFI_DEVICE_ERROR  OTG fault reported.
  @retval EFI_TIMEOUT       Still in a charging state after NCP1854_OTG_SETTLE_TIMEOUT_MS.
  @return                   Errors from the I2C transfer.
**/
STATIC
EFI_STATUS
Ncp1854WaitForOtgState (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       State;
  UINT32      ElapsedMs;

  State = 0;
  for (ElapsedMs = 0; ElapsedMs < NCP1854_OTG_SETTLE_TIMEOUT_MS; ElapsedMs++) {
    Status = Ncp1854ReadRegister (NCP1854_REG_STATUS, &State);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    State = (UINT8)((State >> NCP1854_STATUS_STATE_SHIFT) & NCP1854_STATUS_STATE_MASK);
    if (State == NCP1854_STATE_OTG_FAULT) {
      DEBUG ((DEBUG_ERROR, "Ncp1854: OTG fault (STATUS state 0x%x)\n", (UINTN)State));
      return EFI_DEVICE_ERROR;
    }
    if (State >= NCP1854_STATE_OTG_SETUP) {
      DEBUG ((DEBUG_INFO, "Ncp1854: OTG state 0x%x after %u ms\n", (UINTN)State, (UINTN)ElapsedMs));
      return EFI_SUCCESS;
    }

    MicroSecondDelay (1000);
  }

  DEBUG ((DEBUG_WARN, "Ncp1854: no OTG state after %u ms (VBUS present?), state 0x%x\n",
          (UINTN)NCP1854_OTG_SETTLE_TIMEOUT_MS, (UINTN)State));
  return EFI_TIMEOUT;
}

EFI_STATUS
EFIAPI
Ncp1854EnableOtg (
  IN BOOLEAN  Enable
  )
{
  EFI_STATUS  Status;
  EFI_STATUS  RestoreStatus;

  Status = Ncp1854EnsureReady ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (!Enable) {
    // Boost off and charging enabled again in one write: OTG_EN = 0, CHG_EN = 1 is
    // the state LK leaves behind [LK ncp1854_hw_init / ncp1854_set_ac_current].
    return Ncp1854UpdateCtrl1 (NCP1854_CTRL1_OTG_MASK, NCP1854_CTRL1_CHG_EN);
  }

  // The boost and the charger are mutually exclusive: park charging first, then
  // start the boost [NCP ncp1854_otg_enable].
  Status = Ncp1854UpdateCtrl1 (NCP1854_CTRL1_CHG_EN, 0);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Ncp1854UpdateCtrl1 (NCP1854_CTRL1_OTG_EN, NCP1854_CTRL1_OTG_EN);
  if (EFI_ERROR (Status)) {
    // The boost is not known to be off: make sure it is, and report the original failure.
    RestoreStatus = Ncp1854UpdateCtrl1 (NCP1854_CTRL1_OTG_MASK, NCP1854_CTRL1_CHG_EN);
    DEBUG ((DEBUG_WARN, "Ncp1854: starting the boost failed (%r), charger restore %r\n",
            Status, RestoreStatus));
    return Status;
  }

  Status = Ncp1854WaitForOtgState ();
  if (EFI_ERROR (Status)) {
    // Boost not running: switch it off and hand the port back to the charger.
    RestoreStatus = Ncp1854UpdateCtrl1 (NCP1854_CTRL1_OTG_MASK, NCP1854_CTRL1_CHG_EN);
    DEBUG ((DEBUG_WARN, "Ncp1854: boost did not start (%r), charger restore %r\n",
            Status, RestoreStatus));
  }

  return Status;
}
