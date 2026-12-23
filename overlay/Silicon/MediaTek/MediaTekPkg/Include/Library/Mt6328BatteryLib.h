/**
  Copyright (c) 2026, V168 port contributors
  SPDX-License-Identifier: BSD-2-Clause-Patent

  MT6328 电池：电压、充电器状态、粗略电量。
**/

#ifndef __MT6328_BATTERY_LIB_H__
#define __MT6328_BATTERY_LIB_H__

/**
  读电池电压（mV）。通过 MT6328 的 AUXADC BATSNS 通道测量。
**/
EFI_STATUS
Mt6328BatteryGetVoltageMv (
  OUT UINT32  *VoltageMv
  );

/**
  充电器是否接入（PMIC 的 CHRDET 位）。
**/
BOOLEAN
Mt6328BatteryChargerPresent (
  VOID
  );

/**
  由开路电压估算电量百分比（0–100），用主线驱动的电压表线性插值。
  没有电量计，只是粗略估计。
**/
UINT32
Mt6328BatteryCapacityPercent (
  IN UINT32  VoltageMv
  );

#endif
