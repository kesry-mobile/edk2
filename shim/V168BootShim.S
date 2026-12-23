// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// V168（MT6737T）的 32 位入口 shim。
//
// 原厂 LK 不切换到 AArch64，而是按 32 位协议跳到 boot.img 的 kernel_addr
// （V168 固定为 0x40200000）。本 shim 占据第一页，把紧随其后的 EDK2 固件卷
// （已经在最终位置）交给 ATF，由 ATF 切到 AArch64 后跳过去：
//
//   r0 = 0x82000200（MTK_SIP_KERNEL_BOOT_AARCH32）
//   r1 = 固件卷入口（0x40201000）
//   r2 = LK 准备好的设备树指针（原样保留，ATF 会把它放进 x0）
//   r4 = 1
//
// ATF 侧的处理（联发科公开的 ATF：plat/mediatek/common/mtk_plat_common.c 的
// boot_to_kernel / save_kernel_info，以及手机平台的 bl31_plat_get_next_kernel64_ep_info）：
//   r1 → 跳转目标，只要求非 0，没有对齐或范围检查；
//   r2 → 固件的 x0，r3 → 固件的 x1；
//   r4 非 0 → 按 64 位内核处理，硬件实现了 EL2 就进 EL2，否则进 EL1。
// 本机 ATF（android/tee1.img，2017-09 构建）里有这段代码的函数名和日志字符串。
// 
// 第一个字同时是两种指令集下的合法指令：AArch32 下是「跳到 32 位入口」，
// AArch64 下是一条无副作用的逻辑运算（只写 x18），随后执行第二个字的
// AArch64 分支，直接跳到固件卷。这样即使哪天 LK 改成走 K64 路径，镜像也能用。
// 做法与 gitlab.com/sleirsgoevy/zimage64 的入口相同。
//
// 常量与 overlay/Platforms/V168/v168Pkg 以及 UPSTREAM 之外的平台配置必须一致：
//   FD_BASE = Resources/Configs/v168.toml 的 uefi_fd.base
//   页大小  = tools/bootimg.py 的 SHIM_SIZE

    .syntax unified
    // 不在这里写 .arch：它会覆盖命令行的 -march=armv7ve（armv7-a + TrustZone + 虚拟化），
    // 而 smc 需要 TrustZone。架构由 Makefile 的 -march 决定。
    .arm

    .section .text.shim, "ax"
    .global _start

_start:
    // 偏移 0x00。目标在 0x50：imm24 = (0x50 - 8) / 4 = 0x12，
    // AArch64 解码时 Rd 字段因此是 18（x18），不会碰 x0 里的设备树指针。
    b aarch32_entry

    // 偏移 0x04。AArch64：b aarch64_entry（目标 0x14，imm26 = 4）。AArch32 永远执行不到。
    .inst 0x14000004

    // 偏移 0x08..0x13：保留，填零。
    .org 0x14
aarch64_entry:
    // x16 = 0x40201000（固件卷入口）
    .inst 0xD2820010          // movz x16, #0x1000
    .inst 0xF2A80410          // movk x16, #0x4020, lsl #16
    .inst 0xD61F0200          // br   x16

    .org 0x50
aarch32_entry:
    ldr r0, =0x82000200
    ldr r1, =0x40201000
    mov r4, #1
    smc #0

    // ATF 正常情况下不会返回；返回了就原地等待看门狗。
    b .

    .ltorg
