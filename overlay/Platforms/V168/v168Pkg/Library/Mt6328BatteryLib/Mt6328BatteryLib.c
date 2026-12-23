/**
  Copyright (c) 2026, V168 port contributors
  SPDX-License-Identifier: BSD-2-Clause-Patent

  MT6328 电池：电池电压、充电器是否接入、粗略电量百分比。

  寄存器事实全部来自本机主线驱动 kernel/drivers/power/supply/mt6328_battery.c
  （它又取自厂商 pmic_auxadc.c 与 upmu_hw.h）：

    时钟与输入缓冲（auxadc_init）：
      TOP_CKPDN_CON0  0x023C  bit 9  AUXADC_SMPS_CK_PDN    清 0 = 开
      TOP_CKPDN_CON1  0x0242  bit 10 AUXADC_CK_PDN         清 0 = 开
      TOP_CKHWEN_CON0 0x0278  bit 3/4 CK_PDN_HWEN/SMPS_CK_PDN_HWEN  清 0 = 关掉硬件门控
      AUXADC_CON0     0x0E94  bit 15 CK_AON                置 1
      AUXADC_CON12    0x0EB0  bit 7  VBUF_EN               置 1
      TOP_CLKSQ       0x028A  CLKSQ_EN_AUX_AP_MODE        置 1
    一次转换（mt6328_auxadc_read）：
      AUXADC_RQST0_SET 0x0E8A 写 1 << 通道号；然后轮询该通道的 "by AP" 寄存器，
      bit 15（AUXADC_READY）为 1 时 bit [14:0] 是结果。
    通道：
      BATSNS（电池电压）通道 0 → ADC23 0x0E2E，分压比 3
      电压 = raw × 3 × 1800 mV / 32768
    充电器：
      CHR_CON0 0x0F48 bit 5 = CHRDET，1 表示检测到充电器
    电量百分比：主线 mt6328_battery_capacity() 的开路电压表（mt6328_ocv_mv / mt6328_ocv_pc），
      线性插值。这只是粗略估计（无电量计），够 UEFI 显示用。

  通过 gMediaTekPmicWrapperProtocol 访问寄存器（16 位 pwrap 地址）。
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/Mt6328BatteryLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/MtkPmicWrapper.h>

#define MT6328_TOP_CKPDN_CON0       0x023C
#define MT6328_TOP_CKPDN_CON1       0x0242
#define MT6328_TOP_CKHWEN_CON0      0x0278
#define MT6328_TOP_CLKSQ            0x028A
#define MT6328_AUXADC_CON0          0x0E94
#define MT6328_AUXADC_CON12         0x0EB0
#define MT6328_AUXADC_RQST0_SET     0x0E8A
#define MT6328_AUXADC_BATSNS        0x0E2E
#define MT6328_CHR_CON0             0x0F48

#define AUXADC_SMPS_CK_PDN          BIT9
#define AUXADC_CK_PDN               BIT10
#define AUXADC_CK_PDN_HWEN          BIT3
#define AUXADC_SMPS_CK_PDN_HWEN     BIT4
#define AUXADC_CK_AON               BIT15
#define AUXADC_VBUF_EN              BIT7
#define CLKSQ_EN_AUX_AP_MODE        BIT8
#define AUXADC_READY                BIT15
#define AUXADC_DATA_MASK            0x7FFF
#define CHRDET_BIT                  BIT5

#define BATSNS_DIVIDER              3
#define AUXADC_FULL_RANGE_MV        1800
#define AUXADC_PRECISE              32768

//
// Open-circuit voltage (mV) -> capacity (percent), from the mainline driver.
//
STATIC CONST UINT32  mOcvMv[] = {
  3400, 3420, 3500, 3600, 3661, 3671, 3676, 3680,
  3683, 3686, 3693, 3704, 3712, 3719, 3727, 3734,
  3739, 3743, 3747, 3752, 3757, 3761, 3765, 3768,
  3772, 3774, 3776, 3779, 3781, 3784, 3787, 3790,
  3793, 3797, 3800, 3804, 3809, 3813, 3817, 3822,
  3827, 3833, 3839, 3845, 3853, 3862, 3872, 3886,
  3899, 3911, 3921, 3930, 3939, 3948, 3957, 3965,
  3974, 3983, 3992, 4001, 4012, 4025, 4038, 4051,
  4063, 4073, 4084, 4096, 4109, 4121, 4134, 4147,
  4160, 4173, 4187, 4200, 4213, 4227, 4241, 4256,
  4270, 4286, 4302, 4322,
};

STATIC CONST UINT32  mOcvPc[] = {
  0, 1, 2, 3, 5, 6, 7, 8,
  9, 11, 12, 13, 14, 15, 17, 18,
  19, 20, 21, 23, 24, 25, 26, 28,
  29, 30, 31, 32, 34, 35, 36, 37,
  38, 40, 41, 42, 43, 44, 46, 47,
  48, 49, 51, 52, 53, 54, 55, 57,
  58, 59, 60, 61, 63, 64, 65, 66,
  67, 69, 70, 71, 72, 73, 75, 76,
  77, 78, 79, 81, 82, 83, 84, 86,
  87, 88, 89, 90, 92, 93, 94, 95,
  96, 98, 99, 100,
};

STATIC MTK_PMIC_WRAPPER_PROTOCOL  *mPmicWrapper = NULL;
STATIC BOOLEAN                     mAuxadcReady  = FALSE;

STATIC
VOID
PmicRmw (
  IN UINT16  Address,
  IN UINT16  ClearBits,
  IN UINT16  SetBits)
{
  UINT16  Value;

  mPmicWrapper->Read (Address, &Value);
  Value = (UINT16)((Value & ~ClearBits) | SetBits);
  mPmicWrapper->Write (Address, Value);
}

STATIC
EFI_STATUS
AuxadcInit (
  VOID)
{
  PmicRmw (MT6328_TOP_CKPDN_CON0, AUXADC_SMPS_CK_PDN, 0);                   // smps clock ungated
  PmicRmw (MT6328_TOP_CKPDN_CON1, AUXADC_CK_PDN, 0);                        // core clock ungated
  PmicRmw (MT6328_TOP_CKHWEN_CON0, AUXADC_CK_PDN_HWEN | AUXADC_SMPS_CK_PDN_HWEN, 0); // hw gating off
  PmicRmw (MT6328_AUXADC_CON0, 0, AUXADC_CK_AON);                           // ck_aon
  PmicRmw (MT6328_AUXADC_CON12, 0, AUXADC_VBUF_EN);                         // vbuf
  PmicRmw (MT6328_TOP_CLKSQ, 0, CLKSQ_EN_AUX_AP_MODE);                      // clock squelch

  mAuxadcReady = TRUE;
  return EFI_SUCCESS;
}

/**
  Start one conversion on a channel and wait for its ready bit.
  Channel 0 (BATSNS) reads ADC23; the caller passes the "by AP" register.
**/
STATIC
EFI_STATUS
AuxadcRead (
  IN  UINT16  RqstBit,
  IN  UINT16  AdcReg,
  OUT UINT16  *Raw)
{
  UINT16  Value;
  UINT32  Tries;

  if (!mAuxadcReady) {
    AuxadcInit ();
  }

  mPmicWrapper->Write (MT6328_AUXADC_RQST0_SET, (UINT16)(1U << RqstBit));

  // The mainline driver polls up to 100 times with 100-200 us delays.
  for (Tries = 0; Tries < 100; Tries++) {
    mPmicWrapper->Read (AdcReg, &Value);
    if ((Value & AUXADC_READY) != 0) {
      *Raw = (UINT16)(Value & AUXADC_DATA_MASK);
      return EFI_SUCCESS;
    }

    MicroSecondDelay (150);
  }

  return EFI_TIMEOUT;
}

EFI_STATUS
Mt6328BatteryGetVoltageMv (
  OUT UINT32  *VoltageMv)
{
  EFI_STATUS  Status;
  UINT16      Raw;

  if ((VoltageMv == NULL) || (mPmicWrapper == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Status = AuxadcRead (0, MT6328_AUXADC_BATSNS, &Raw);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  *VoltageMv = ((UINT32)Raw * BATSNS_DIVIDER * AUXADC_FULL_RANGE_MV) / AUXADC_PRECISE;
  return EFI_SUCCESS;
}

BOOLEAN
Mt6328BatteryChargerPresent (
  VOID)
{
  UINT16  Value;

  if (mPmicWrapper == NULL) {
    return FALSE;
  }

  mPmicWrapper->Read (MT6328_CHR_CON0, &Value);
  return ((Value & CHRDET_BIT) != 0);
}

UINT32
Mt6328BatteryCapacityPercent (
  IN UINT32  VoltageMv)
{
  UINT32  Index;

  if (VoltageMv <= mOcvMv[0]) {
    return 0;
  }

  if (VoltageMv >= mOcvMv[ARRAY_SIZE (mOcvMv) - 1]) {
    return 100;
  }

  for (Index = 1; Index < ARRAY_SIZE (mOcvMv); Index++) {
    if (VoltageMv <= mOcvMv[Index]) {
      UINT32  Span = mOcvMv[Index] - mOcvMv[Index - 1];
      UINT32  Part = VoltageMv - mOcvMv[Index - 1];

      return mOcvPc[Index - 1] + ((mOcvPc[Index] - mOcvPc[Index - 1]) * Part) / Span;
    }
  }

  return 100;
}

RETURN_STATUS
EFIAPI
Mt6328BatteryLibConstructor (
  VOID)
{
  EFI_STATUS  Status;

  Status = gBS->LocateProtocol (&gMediaTekPmicWrapperProtocolGuid, NULL, (VOID **)&mPmicWrapper);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "MT6328 battery: PMIC wrapper protocol missing (%r)\n", Status));
    return EFI_SUCCESS; // the consumer must still come up; reads report the failure
  }

  AuxadcInit ();

  {
    UINT32  Mv;
    UINT32  Pc;

    if (!EFI_ERROR (Mt6328BatteryGetVoltageMv (&Mv))) {
      Pc = Mt6328BatteryCapacityPercent (Mv);
      DEBUG ((DEBUG_INFO, "MT6328 battery: %u mV (~%u%%), charger %a\n", Mv, Pc, Mt6328BatteryChargerPresent () ? "present" : "absent"));
    } else {
      DEBUG ((DEBUG_WARN, "MT6328 battery: AUXADC timed out\n"));
    }
  }

  return EFI_SUCCESS;
}
