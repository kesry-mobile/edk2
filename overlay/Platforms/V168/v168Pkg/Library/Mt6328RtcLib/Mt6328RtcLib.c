/**
  Copyright (c) 2026, V168 port contributors
  SPDX-License-Identifier: BSD-2-Clause-Patent

  MT6328 RTC 的 RealTimeClockLib 实现（替换上游的空实现）。

  寄存器事实（每条都有来源）：
    地址        LK 平台头 platform/mt6735/include/platform/mt_rtc_hw.h（RTC_BASE = 0x4000，
                pwrap 地址，见 mt_reg_base.h）：
                  RTC_BBPU 0x4000、RTC_TC_SEC 0x400A、RTC_TC_MIN 0x400C、RTC_TC_HOU 0x400E、
                  RTC_TC_DOM 0x4010、RTC_TC_DOW 0x4012、RTC_TC_MTH 0x4014、RTC_TC_YEA 0x4016、
                  RTC_PROT 0x4036、RTC_WRTGR 0x403C、RTC_CON 0x403E
    位          同一头：RTC_BBPU_KEY = 0x43 << 8、RTC_BBPU_RELOAD = bit5、RTC_BBPU_CBUSY = bit6、
                RTC_PROT_UNLOCK1 = 0x586A、RTC_PROT_UNLOCK2 = 0x9136
    序列        厂商内核 drivers/misc/mediatek/rtc/mtk_rtc_hal_common.c：
                  rtc_writeif_unlock()：PROT = UNLOCK1 → trigger → PROT = UNLOCK2 → trigger
                  rtc_write_trigger()：WRTGR = 1，然后等 BBPU.CBUSY 清零
                  hal_rtc_get_tick_time()：BBPU |= KEY|RELOAD → trigger → 读 TC → 若 SEC 变小则重读
                  hal_rtc_set_tick_time()：YEA、MTH、DOM、HOU、MIN、SEC 依次写，再 trigger
    数据格式   时间计数器全是 BCD；年份以 1968 为 0（mtk_rtc_common.c RTC_MIN_YEAR），
                月份 1–12，星期 1–7
    可写性      LK 的 rtc.c 在离开时不重新上锁 PROT（lk/platform/mt6735/mt_rtc.c）；
                本库每次写之前都重新解锁，所以不依赖 LK 的状态。

  本库只在 DXE 阶段使用（RealTimeClockRuntimeDxe），通过 gMediaTekPmicWrapperProtocol 访问寄存器。
**/

#include <PiDxe.h>
#include <Uefi/UefiBaseType.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/RealTimeClockLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/MtkPmicWrapper.h>

//
// MT6328 RTC registers (pwrap addresses)
//
#define MT6328_RTC_BBPU      0x4000
#define MT6328_RTC_TC_SEC    0x400A
#define MT6328_RTC_TC_MIN    0x400C
#define MT6328_RTC_TC_HOU    0x400E
#define MT6328_RTC_TC_DOM    0x4010
#define MT6328_RTC_TC_DOW    0x4012
#define MT6328_RTC_TC_MTH    0x4014
#define MT6328_RTC_TC_YEA    0x4016
#define MT6328_RTC_PROT      0x4036
#define MT6328_RTC_WRTGR     0x403C

#define MT6328_BBPU_RELOAD   BIT5
#define MT6328_BBPU_CBUSY    BIT6
#define MT6328_BBPU_KEY      (0x43u << 8)
#define MT6328_PROT_UNLOCK1  0x586A
#define MT6328_PROT_UNLOCK2  0x9136

#define MT6328_RTC_MIN_YEAR  1968
#define MT6328_RTC_BUSY_TRIES  200000   // ~ a few hundred ms of MMIO polling

STATIC MTK_PMIC_WRAPPER_PROTOCOL  *mPmicWrapper = NULL;

//
// BCD helpers
//
STATIC
UINT8
BcdToBin (
  IN UINT8  Bcd
  )
{
  return (UINT8)(((Bcd >> 4) * 10) + (Bcd & 0x0F));
}

STATIC
UINT8
BinToBcd (
  IN UINT8  Value
  )
{
  return (UINT8)(((Value / 10) << 4) | (Value % 10));
}

STATIC
EFI_STATUS
RtcRead (
  IN  UINT16  Address,
  OUT UINT16  *Value
  )
{
  return mPmicWrapper->Read (Address, Value);
}

STATIC
EFI_STATUS
RtcWrite (
  IN UINT16  Address,
  IN UINT16  Value
  )
{
  return mPmicWrapper->Write (Address, Value);
}

/**
  Wait for CBUSY to clear after a WRTGR write. Returns EFI_TIMEOUT if it never does.
**/
STATIC
EFI_STATUS
RtcWaitReady (
  VOID)
{
  UINT16  Bbpu;
  UINT32  Tries = MT6328_RTC_BUSY_TRIES;

  while (Tries-- != 0) {
    RtcRead (MT6328_RTC_BBPU, &Bbpu);
    if ((Bbpu & MT6328_BBPU_CBUSY) == 0) {
      return EFI_SUCCESS;
    }
    MicroSecondDelay (10);
  }

  DEBUG ((DEBUG_ERROR, "MT6328 RTC: CBUSY never cleared\n"));
  return EFI_TIMEOUT;
}

/**
  Trigger a write: WRTGR = 1, then wait until the RTC domain has latched it.
**/
STATIC
EFI_STATUS
RtcWriteTrigger (
  VOID)
{
  EFI_STATUS  Status;

  Status = RtcWrite (MT6328_RTC_WRTGR, 1);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return RtcWaitReady ();
}

/**
  Unlock write protection (RTC_PROT) with the two-step key sequence.
**/
STATIC
EFI_STATUS
RtcUnlock (
  VOID)
{
  EFI_STATUS  Status;

  Status = RtcWrite (MT6328_RTC_PROT, MT6328_PROT_UNLOCK1);
  if (!EFI_ERROR (Status)) {
    Status = RtcWriteTrigger ();
  }

  if (!EFI_ERROR (Status)) {
    Status = RtcWrite (MT6328_RTC_PROT, MT6328_PROT_UNLOCK2);
  }

  if (!EFI_ERROR (Status)) {
    Status = RtcWriteTrigger ();
  }

  return Status;
}

/**
  Read the time counters once. SEC/MIN/HOU/DOM/MTH/YEA are BCD; DOW is plain.
**/
STATIC
EFI_STATUS
RtcGetTick (
  OUT UINT16  *Sec,
  OUT UINT16  *Min,
  OUT UINT16  *Hou,
  OUT UINT16  *Dom,
  OUT UINT16  *Dow,
  OUT UINT16  *Mth,
  OUT UINT16  *Yea)
{
  EFI_STATUS  Status;

  Status = RtcRead (MT6328_RTC_TC_SEC, Sec);
  if (!EFI_ERROR (Status)) {
    Status = RtcRead (MT6328_RTC_TC_MIN, Min);
  }

  if (!EFI_ERROR (Status)) {
    Status = RtcRead (MT6328_RTC_TC_HOU, Hou);
  }

  if (!EFI_ERROR (Status)) {
    Status = RtcRead (MT6328_RTC_TC_DOW, Dow);
  }

  if (!EFI_ERROR (Status)) {
    Status = RtcRead (MT6328_RTC_TC_DOM, Dom);
  }

  if (!EFI_ERROR (Status)) {
    Status = RtcRead (MT6328_RTC_TC_MTH, Mth);
  }

  if (!EFI_ERROR (Status)) {
    Status = RtcRead (MT6328_RTC_TC_YEA, Yea);
  }

  return Status;
}

EFI_STATUS
EFIAPI
LibGetTime (
  OUT EFI_TIME              *Time,
  OUT EFI_TIME_CAPABILITIES *Capabilities)
{
  EFI_STATUS  Status;
  UINT16      Bbpu;
  UINT16      Sec;
  UINT16      Min;
  UINT16      Hou;
  UINT16      Dom;
  UINT16      Dow;
  UINT16      Mth;
  UINT16      Yea;

  if (Time == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (mPmicWrapper == NULL) {
    return EFI_NOT_READY;
  }

  if (Capabilities != NULL) {
    Capabilities->Accuracy   = 0;
    Capabilities->Resolution = 1;
    Capabilities->SetsToZero = FALSE;
  }

  // Reload the counters from the RTC domain into the readable latch, then read.
  Status = RtcRead (MT6328_RTC_BBPU, &Bbpu);
  if (!EFI_ERROR (Status)) {
    Status = RtcWrite (MT6328_RTC_BBPU, (UINT16)(Bbpu | MT6328_BBPU_KEY | MT6328_BBPU_RELOAD));
  }

  if (!EFI_ERROR (Status)) {
    Status = RtcWriteTrigger ();
  }

  if (!EFI_ERROR (Status)) {
    Status = RtcGetTick (&Sec, &Min, &Hou, &Dom, &Dow, &Mth, &Yea);
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  // If the second carried while we were reading, read again (vendor hal_rtc_get_tick_time).
  {
    UINT16  SecAgain;

    Status = RtcRead (MT6328_RTC_TC_SEC, &SecAgain);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    if (SecAgain < Sec) {
      Status = RtcGetTick (&Sec, &Min, &Hou, &Dom, &Dow, &Mth, &Yea);
      if (EFI_ERROR (Status)) {
        return Status;
      }
    }
  }

  Time->Year       = (UINT16)(MT6328_RTC_MIN_YEAR + BcdToBin ((UINT8)Yea));
  Time->Month      = BcdToBin ((UINT8)Mth);
  Time->Day        = BcdToBin ((UINT8)Dom);
  Time->Hour       = BcdToBin ((UINT8)Hou);
  Time->Minute     = BcdToBin ((UINT8)Min);
  Time->Second     = BcdToBin ((UINT8)Sec);
  Time->Nanosecond = 0;
  Time->TimeZone   = EFI_UNSPECIFIED_TIMEZONE;
  Time->Daylight   = 0;

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
LibSetTime (
  IN EFI_TIME  *Time)
{
  EFI_STATUS  Status;

  if (Time == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if ((Time->Year < MT6328_RTC_MIN_YEAR) || (Time->Year > MT6328_RTC_MIN_YEAR + 127) ||
      (Time->Month < 1) || (Time->Month > 12) || (Time->Day < 1) || (Time->Day > 31) ||
      (Time->Hour > 23) || (Time->Minute > 59) || (Time->Second > 59))
  {
    return EFI_INVALID_PARAMETER;
  }

  if (mPmicWrapper == NULL) {
    return EFI_NOT_READY;
  }

  // Unlock, then write in the vendor order (YEA, MTH, DOM, HOU, MIN, SEC) and trigger.
  Status = RtcUnlock ();
  if (!EFI_ERROR (Status)) {
    Status = RtcWrite (MT6328_RTC_TC_YEA, BinToBcd ((UINT8)(Time->Year - MT6328_RTC_MIN_YEAR)));
  }

  if (!EFI_ERROR (Status)) {
    Status = RtcWrite (MT6328_RTC_TC_MTH, BinToBcd (Time->Month));
  }

  if (!EFI_ERROR (Status)) {
    Status = RtcWrite (MT6328_RTC_TC_DOM, BinToBcd (Time->Day));
  }

  if (!EFI_ERROR (Status)) {
    Status = RtcWrite (MT6328_RTC_TC_HOU, BinToBcd (Time->Hour));
  }

  if (!EFI_ERROR (Status)) {
    Status = RtcWrite (MT6328_RTC_TC_MIN, BinToBcd (Time->Minute));
  }

  if (!EFI_ERROR (Status)) {
    Status = RtcWrite (MT6328_RTC_TC_SEC, BinToBcd (Time->Second));
  }

  if (!EFI_ERROR (Status)) {
    Status = RtcWriteTrigger ();
  }

  // Lock again (PROT = 0); the vendor leaves it unlocked, but there is no reason to.
  if (!EFI_ERROR (Status)) {
    RtcWrite (MT6328_RTC_PROT, 0);
    RtcWriteTrigger ();
  }

  return Status;
}

/**
  The MT6328 RTC has no alarm wired to a wake source in UEFI on this board
  (the power-on alarm lives in RTC_PDN1/SPAR0/SPAR1 and is managed by LK), so
  wakeup timers are reported as unsupported.
**/
EFI_STATUS
EFIAPI
LibGetWakeupTime (
  OUT BOOLEAN   *Enabled,
  OUT BOOLEAN   *Pending,
  OUT EFI_TIME  *Time)
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
LibSetWakeupTime (
  IN BOOLEAN    Enabled,
  OUT EFI_TIME  *Time)
{
  return EFI_UNSUPPORTED;
}

/**
  Called from RealTimeClockRuntimeDxe's entry point. Nothing to initialise:
  the RTC has been running since the PMIC was powered (LK relies on it too).
**/
EFI_STATUS
EFIAPI
LibRtcInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable)
{
  EFI_TIME  Time;

  EFI_STATUS  Status;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  // gBS is only valid before ExitBootServices; GetTime/SetTime may be called
  // from the runtime driver afterwards, so cache the protocol pointer now.
  Status = gBS->LocateProtocol (&gMediaTekPmicWrapperProtocolGuid, NULL, (VOID **)&mPmicWrapper);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "MT6328 RTC: PMIC wrapper protocol missing (%r)\n", Status));
    return EFI_SUCCESS; // the runtime driver must still install; GetTime reports NOT_READY
  }

  // Reading once here proves the pwrap path works before the first caller asks.
  if (!EFI_ERROR (LibGetTime (&Time, NULL))) {
    DEBUG ((DEBUG_INFO, "MT6328 RTC: %04u-%02u-%02u %02u:%02u:%02u\n", Time.Year, Time.Month, Time.Day, Time.Hour, Time.Minute, Time.Second));
  }

  return EFI_SUCCESS;
}
