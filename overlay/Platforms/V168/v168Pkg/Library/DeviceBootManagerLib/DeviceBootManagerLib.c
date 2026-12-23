/**
  Copyright (c) 2026, V168 port contributors
  SPDX-License-Identifier: BSD-2-Clause-Patent

  V168 对上游启动管理器（SiliciumPkg/Library/BootManagerLib）的平台补充。
  上游在没有可启动的系统时显示「找不到系统」，10 秒后关机。V168 没有串口，
  调试日志放在 ramoops 里，关机会丢掉这段内存，所以这里改为：
    1. 进入启动管理器界面（可以在这里验证显示和按键）；
    2. 退出界面后冷重启，设备回到 boot 分区里的系统，这次 UEFI 的日志
       可以从 Linux 的 /sys/fs/pstore/console-ramoops-0 读出来。
**/

#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/DeviceBootManagerLib.h>
#include <Library/Mt6328BatteryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/MsBootOptionsLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

/**
  在启动管理器界面之前显示一行电池状态。AUXADC 或 PMIC 不可用时什么都不显示，
  不影响启动。
**/
STATIC
VOID
PrintBatteryStatus (
  VOID)
{
  EFI_STATUS  Status;
  UINT32      VoltageMv;

  Status = Mt6328BatteryGetVoltageMv (&VoltageMv);
  if (EFI_ERROR (Status)) {
    return;
  }

  Print (
    L"Battery: %u mV (%u%%)  Charger: %s\r\n",
    VoltageMv,
    Mt6328BatteryCapacityPercent (VoltageMv),
    Mt6328BatteryChargerPresent () ? L"connected" : L"not connected"
    );
}

EFI_HANDLE
EFIAPI
DeviceBootManagerBeforeConsole (
  OUT EFI_DEVICE_PATH_PROTOCOL  **DevicePath,
  OUT BDS_CONSOLE_CONNECT_ENTRY **PlatformConsoles)
{
  return NULL;
}

EFI_DEVICE_PATH_PROTOCOL**
EFIAPI
DeviceBootManagerAfterConsole (
  VOID)
{
  PrintBatteryStatus ();

  return NULL;
}

EFI_DEVICE_PATH_PROTOCOL**
EFIAPI
DeviceBootManagerOnDemandConInConnect (
  VOID)
{
  return NULL;
}

VOID
EFIAPI
DeviceBootManagerProcessBootCompletion (
  OUT EFI_BOOT_MANAGER_LOAD_OPTION  *BootOption)
{
  return;
}

EFI_STATUS
EFIAPI
DeviceBootManagerPriorityBoot (
  IN OUT EFI_BOOT_MANAGER_LOAD_OPTION  *BootOption)
{
  return EFI_SUCCESS;
}

VOID
EFIAPI
DeviceBootManagerUnableToBoot (
  VOID)
{
  EFI_BOOT_MANAGER_LOAD_OPTION  LoadOption;
  EFI_STATUS                    Status;

  DEBUG ((DEBUG_ERROR, "V168: no bootable OS was found, entering the boot manager\n"));

  Status = MsBootOptionsLibGetBootManagerMenu (&LoadOption, NULL);
  if (!EFI_ERROR (Status)) {
    EfiBootManagerBoot (&LoadOption);
    EfiBootManagerFreeLoadOption (&LoadOption);
  }

  // Give the message above time to reach the log before the reset
  DEBUG ((DEBUG_ERROR, "V168: boot manager exited, rebooting into the boot partition\n"));
  gBS->Stall (200000);
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  CpuDeadLoop ();
}

VOID
EFIAPI
DeviceBootManagerBdsEntry (
  VOID)
{
  return;
}
