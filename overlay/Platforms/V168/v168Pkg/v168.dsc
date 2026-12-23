##
#  Copyright (c) 2011 - 2022, ARM Limited. All rights reserved.
#  Copyright (c) 2014, Linaro Limited. All rights reserved.
#  Copyright (c) 2015 - 2020, Intel Corporation. All rights reserved.
#  Copyright (c) 2018, Bingxing Wang. All rights reserved.
#  Copyright (c) Microsoft Corporation.
#  Copyright (c) 2026, V168 port contributors
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

################################################################################
#
# Defines Section - statements that will be processed to create a Makefile.
#
################################################################################
[Defines]
  PLATFORM_NAME                  = v168
  PLATFORM_GUID                  = 7C3A1B28-6A0E-4B8E-9E53-2D2B56B7F168
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/v168Pkg
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = RELEASE|DEBUG
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = v168Pkg/v168.fdf

  #
  # 显示用本平台自己的驱动（LK 帧缓冲的行距是 2944 字节，不是 720×4），
  # 所以不走上游的 SimpleFbDxe。
  #
  USE_CUSTOM_DISPLAY_DRIVER      = 1

  #
  # MT6735Pkg 的 SoC 型号：0 = MT6735，1 = MT8735。
  # MT6737T 与 MT6735 是同一代同一套寄存器（GIC、TOPRGU、CPUXGPT、pwrap、MSDC）。
  #
  SOC_TYPE                       = 0

!include MT6735Pkg/MT6735Pkg.dsc.inc

[PcdsFixedAtBuild]
  #
  # DDR Memory
  #
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x40000000

  #
  # UEFI Stack
  #
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0x40000000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x40000

  #
  # SMBIOS
  #
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"V168"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"V168 (MT6737T)"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"v168"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"V168_MT6737T"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"V168"

  #
  # LK 留下的帧缓冲（NT35521 面板，720×1280，32 位色，行距 2944 字节）
  #
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth|720
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight|1280
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth|32

  #
  # UEFI 变量的持久化
  # 上游把变量放在内存里（PcdEmuVariableNvModeEnable），每次开机都回到默认值。
  # 这里把变量存储区指到一段重启后内容会保留的 DRAM：厂商设备树里的
  # minirdump-reserved-memory@43ff0000（64 KiB）。preloader 和 LK 在正常启动时不碰它
  # （只有内核崩溃时 AEE 的 minirdump 会写），VariableRuntimeDxe 启动时校验存储头的
  # 大小和签名，有效就沿用、无效就重新初始化，所以第一次开机或内容损坏都不会出问题。
  # 大小必须等于 PcdVariableStoreSize 的默认值 64 KiB。
  #
  gEfiMdeModulePkgTokenSpaceGuid.PcdEmuVariableNvStoreReserved|0x43FF0000

[LibraryClasses]
  #
  # Memory Libraries
  #
  MemoryMapLib|v168Pkg/Library/MemoryMapLib/MemoryMapLib.inf

  #
  # Input Libraries
  #
  KeypadDeviceLib|v168Pkg/Library/KeypadDeviceLib/KeypadDeviceLib.inf

  #
  # Boot Manager Libraries
  # 找不到可启动的系统时进入启动管理器界面，退出后重启而不是关机（保住 ramoops 里的日志）。
  #
  DeviceBootManagerLib|v168Pkg/Library/DeviceBootManagerLib/DeviceBootManagerLib.inf

  #
  # Storage Libraries
  # MT6735 的 MSDC（eMMC / TF 卡）SoC 相关部分：时钟、电源、引脚复用。覆盖 MediaTekPkg.dsc.inc 的空实现。
  #
  MsdcImplLib|MT6735Pkg/Library/MsdcImplLib/MsdcImplLib.inf

  #
  # USB Libraries
  # MT6735 I2C1 轮询驱动 + NCP1854 OTG 升压开关（USB 主机模式的 5 V VBUS 由充电芯片提供）。
  #
  Mt6735I2cLib|MT6735Pkg/Library/Mt6735I2cLib/Mt6735I2cLib.inf
  Ncp1854Lib|MT6735Pkg/Library/Ncp1854Lib/Ncp1854Lib.inf

  #
  # RTC
  # MT6328 的实时时钟，替换上游那个每次开机都从 2019-01-01 开始的空实现。
  #
  RealTimeClockLib|v168Pkg/Library/Mt6328RtcLib/Mt6328RtcLib.inf

  #
  # Battery
  # MT6328 的电池电压（AUXADC）、充电器检测、粗略电量；启动管理器界面显示一行。
  #
  Mt6328BatteryLib|v168Pkg/Library/Mt6328BatteryLib/Mt6328BatteryLib.inf

  #
  # Debug Libraries
  # DEBUG 构建把日志同时写到屏幕（按 2944 字节行距）和 ramoops 控制台区，
  # 重启后可以从 Linux 的 /sys/fs/pstore/console-ramoops-0 读回。
  #
!if $(TARGET) == DEBUG
  SerialPortLib|v168Pkg/Library/V168SerialPortLib/V168SerialPortLib.inf
!endif

[Components]
  #
  # Input
  #
  SiliciumPkg/Drivers/KeypadDxe/KeypadDxe.inf
  SiliciumPkg/Drivers/KeypadDeviceDxe/KeypadDeviceDxe.inf

  #
  # Display
  #
  v168Pkg/Drivers/LkFrameBufferDxe/LkFrameBufferDxe.inf

  #
  # PMIC
  # MT6328：稳压器、电源键、Home 键。替换上游只读按键的版本（两者都安装同一个协议，只能放一个）。
  #
  v168Pkg/Drivers/Mt6328PmicDxe/Mt6328PmicDxe.inf

  #
  # Storage
  # MSDC 驱动是上游 MediaTekPkg/Drivers/MsdcDxe 的复制件，修了 PIO 写路径的 FIFO 计数 bug，
  # 并给所有等待加了上限（见该目录的 UPSTREAM-CHANGES.md）。
  #
  MT6735Pkg/Drivers/MsdcDxe/MsdcDxe.inf

  #
  # USB Host
  # MT6735 的 MUSB 主机控制器驱动（EFI_USB2_HC_PROTOCOL），上游没有 MUSB 实现。
  #
  v168Pkg/Drivers/MtkMusbHostDxe/MtkMusbHostDxe.inf
