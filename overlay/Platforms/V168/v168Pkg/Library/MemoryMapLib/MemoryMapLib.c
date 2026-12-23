/**
  Copyright (c) 2026, V168 port contributors
  SPDX-License-Identifier: BSD-2-Clause-Patent

  V168（MT6737T，2 GiB 内存：0x40000000–0xBFFFFFFF）的 UEFI 内存布局。

  入口与上游机型不同：原厂 LK 把 boot.img 的内核段加载到 0x40200000，
  第一页是 32 位入口 shim，固件卷紧随其后（0x40201000），不搬运。

  保留区按本机设备树（kernel/arch/arm64/boot/dts/mediatek/mt6735.dtsi 与
  mt6735-v168-min.dts 的 reserved-memory）和 LK 的用法列出，UEFI 不碰这些区域。
**/

#include <Library/MemoryMapLib.h>

//
// 固件卷（与 Resources/Configs/v168.toml 的 uefi_fd 保持一致）
//
#define V168_FD_BASE  0x40201000
#define V168_FD_SIZE  0x00400000

//
// Linux ramoops（设备树里的 pstore 节点）的控制台区。
// DEBUG 构建把日志追加到这里，映射成不带缓存的，复位或进内核前不用专门回写。
//
#define V168_RAMOOPS_CONSOLE_BASE  0x43F10000
#define V168_RAMOOPS_CONSOLE_SIZE  0x00010000

//
// LK 留下的帧缓冲（NT35521，720×1280，行距 2944 字节）
//
#define V168_FB_BASE  0xBF330000
#define V168_FB_SIZE  0x00C90000

STATIC
EFI_MEMORY_REGION_DESCRIPTOR
gMemoryDescriptor[] = {
  // Name, Address, Length, HobOption, ResourceType, ResourceAttribute, MemoryType, ArmAttribute

  // DDR Regions
  {"UEFI Stack",         0x40000000, 0x00040000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
  {"Boot Shim",          0x40200000, 0x00001000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
  {"UEFI FD",            V168_FD_BASE, V168_FD_SIZE, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
  {"DXE Heap",           0x40601000, 0x029FF000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK},

  // Reserved Regions
  {"ATF Reserved",       0x43000000, 0x00030000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},
  {"Ram Console",        0x43F00000, 0x00010000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},
  {"Persistent Log",     V168_RAMOOPS_CONSOLE_BASE, V168_RAMOOPS_CONSOLE_SIZE, AddMem, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED},
  {"Pstore Reserved",    0x43F20000, 0x000D0000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},
  // minirdump 区：内核崩溃时 AEE 会写；UEFI 把它当作持久化的变量存储区（见 v168.dsc 的 PcdEmuVariableNvStoreReserved）
  {"UEFI Variable Store", 0x43FF0000, 0x00010000, AddMem, SYS_MEM, SYS_MEM_CAP, RtData, WRITE_BACK},
  {"LK Device Tree",     0x4E000000, 0x00200000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},
  {"Modem Reserved",     0x78000000, 0x04D00000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},
  {"Consys Reserved",    0x7E000000, 0x00030000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},
  {"Consys Memory",      0x7F800000, 0x00100000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},
  {"Display Reserved",   V168_FB_BASE, V168_FB_SIZE, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_THROUGH},

  // Register Regions
  {"GIC Distributor",    0x10221000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"GIC CPU Interface",  0x10222000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Infracfg",           0x10000000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"PMIC Wrapper",       0x10001000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Pericfg",            0x10002000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Keypad",             0x10003000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Scpsys",             0x10006000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Pinctrl",            0x10211000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"WatchDog Timer",     0x10212000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"EMI",                0x10203000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"AP Mixed",           0x10209000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"CPUXGPT",            0x10200000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Top Ck Gen",         0x10210000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"UART0",              0x11002000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"USB Controller",     0x11200000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"USB PHY",            0x11210000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"MSDC-0",             0x11230000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"MSDC-1",             0x11240000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"MMSYS Config",       0x14000000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Display OVL",        0x14007000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
};

VOID
GetMemoryMap (
  OUT EFI_MEMORY_REGION_DESCRIPTOR **MemoryDescriptor,
  OUT UINT8                         *MemoryDescriptorCount)
{
  // Pass Data
  *MemoryDescriptor      = gMemoryDescriptor;
  *MemoryDescriptorCount = ARRAY_SIZE (gMemoryDescriptor);
}
