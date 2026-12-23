/**
  Mt6328PmicDxe.c

  MT6328 PMIC driver (MediaTek MT6735/MT6737 family) implementing the upstream
  Mu-Silicium `gMediaTekPmicProtocol` (Silicon/MediaTek/MediaTekPkg/Include/Protocol/MtkPmic.h):
    PowerButtonPressed / HomeButtonPressed / RegulatorSetEnable /
    RegulatorIsEnabled / RegulatorSetVoltage / RegulatorGetVoltage.

  Access to the PMIC goes through `gMediaTekPmicWrapperProtocol`
  (Silicon/MediaTek/MediaTekPkg/Drivers/PmicWrapperDxe), register addresses are
  the PMIC-side pwrap addresses (16 bit).

  Every register value below is taken from vendor sources and marked with its
  origin.  The evidence (with file paths) is in FACTS.md next to this file.
  Short names used in the comments:
    [upmu]      drivers/misc/mediatek/include/mt-plat/mt6735/include/mach/upmu_hw.h
                (vendor kernel LCM-MTK/android_kernel_mediatek_mt6735, cm-14.1;
                byte-identical register map in the LK copy
                platform/mt6735/include/platform/upmu_hw.h of SoCXin/MT6737)
    [pmic.c]    drivers/misc/mediatek/power/mt6735/pmic.c (vendor regulator tables)
    [mainline]  kernel/drivers/regulator/mt6328-regulator.c (V168 tree, with the
                PORT(v168) VPROC fix), kernel/include/linux/mfd/mt6328/registers.h
    [keys]      kernel/drivers/input/keyboard/mtk-pmic-keys.c (mt6328_regs)

  Copyright (c) 2026, V168 port contributors
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <Protocol/MtkPmic.h>
#include <Protocol/MtkPmicWrapper.h>

//
// Chip identity
//
#define MT6328_SWCID  0x0202 // [mainline] MT6328_SWCID; [upmu] MT6328_PMIC_SWCID (bits 15:0)

//
// Keys: TOPSTATUS debounce bits, 0 = pressed
//   [upmu]    MT6328_PMIC_PWRKEY_DEB  = MT6328_TOPSTATUS mask 0x1 shift 1
//             MT6328_PMIC_HOMEKEY_DEB = MT6328_TOPSTATUS mask 0x1 shift 2
//   [keys]    mt6328_regs: status_reg MT6328_TOPSTATUS, masks 0x2 / 0x4, "pressed = !key_deb"
//   LK        platform/mt6735/mt_pmic.c pmic_detect_powerkey()/pmic_detect_homekey():
//             val == 1 -> released, else pressed
// On the V168 board the PMIC "HOMEKEY" input is wired to the upper volume key
// (kernel arch/arm64/boot/dts/mediatek/mt6735-v168-min.dts, &mt6328_keys).
//
#define MT6328_TOPSTATUS        0x0220
#define MT6328_TOPSTATUS_PWRKEY BIT1
#define MT6328_TOPSTATUS_HOMEKEY BIT2

//
// Buck control block (one CON0..CON19 block per buck)
//   EN        CON9 bit 0      [upmu] MT6328_PMIC_RG_VPROC_EN_ADDR = MT6328_VPROC_CON9 shift 0
//   EN status CON9 bit 13     [upmu] MT6328_PMIC_QI_VPROC_EN_*   = MT6328_VPROC_CON9 shift 13
//   VOSEL     CON11 bits 7:0  [upmu] MT6328_PMIC_VPROC_VOSEL_*   = MT6328_VPROC_CON11 mask 0x7F
//   VOSEL_ON  CON12 bits 7:0  [upmu] MT6328_PMIC_VPROC_VOSEL_ON_*
//   VOSEL_SLEEP CON13         [upmu] MT6328_PMIC_VPROC_VOSEL_SLEEP_*
//   VOSEL_CTRL CON7 bit 1     [upmu] MT6328_PMIC_VPROC_VOSEL_CTRL_* = MT6328_VPROC_CON7 shift 1
//
#define MT6328_BUCK_EN_MASK    BIT0
#define MT6328_BUCK_QI_MASK    BIT13
#define MT6328_BUCK_VOSEL_CTRL_MASK BIT1

//
// LDO control: every LDO has "<name>_CON0" with
//   EN        bit 1   [upmu] MT6328_PMIC_RG_VMC_EN_* = MT6328_VMC_CON0 mask 0x1 shift 1
//                      (same shift 1 for all RG_<name>_EN entries: VAUX18, VTCXO_0/1,
//                       VAUD28, VCN28, VCAMA, VCN33_BT/WIFI, VUSB33, VEFUSE, VSIM1/2,
//                       VEMC_3V3, VMCH, VTREF, VMC, VCAMAF, VIO28, VGP1, VIBR, VCAMD,
//                       VRF18_0, VRF18_1, VIO18, VCN18, VCAMIO, VSRAM, VM)
//   EN status bit 15  [upmu] MT6328_PMIC_QI_VMC_EN_* = MT6328_VMC_CON0 shift 15
//   LP mode   bit 0   [upmu] MT6328_PMIC_RG_VMC_MODE_SET_* (left untouched here)
//
#define MT6328_LDO_EN_MASK  BIT1
#define MT6328_LDO_QI_MASK  BIT15

typedef enum {
  Mt6328RegLdoFixed,   // no VOSEL field, one voltage
  Mt6328RegLdoTable,   // VOSEL field, table of voltages
  Mt6328RegLdoLinear,  // VOSEL field, Min + Step * sel
  Mt6328RegBuck        // buck CON block, Min + Step * sel
} MT6328_REGULATOR_TYPE;

typedef struct {
  CONST CHAR8             *Name;
  MT6328_REGULATOR_TYPE   Type;
  UINT16                  EnReg;      // register holding the enable bit
  UINT16                  EnMask;     // enable bit
  UINT16                  QiMask;     // "enabled" status bit in the same register
  UINT16                  VolReg;     // VOSEL register (0 when fixed)
  UINT16                  VolShift;   // VOSEL field lsb
  UINT16                  VolMask;    // VOSEL field (unshifted)
  UINT16                  VolCtrlReg; // buck only: register whose bit 1 selects VolOnReg
  UINT16                  VolOnReg;   // buck only: VOSEL_ON register
  UINT16                  VolSleepReg;// buck only: VOSEL_SLEEP register (VPROC: kept in sync)
  UINT32                  VolMin;     // uV: fixed voltage, table floor or linear minimum
  UINT32                  VolStep;    // uV: linear step
  UINT32                  VolMax;     // uV: table ceiling or linear maximum
  CONST UINT32            *VolTable;  // Mt6328RegLdoTable
  UINT16                  VolTableLen;
  BOOLEAN                 VolReadOnly;// TRUE: voltage may be read but not changed
} MT6328_REGULATOR;

//
// Voltage tables in uV.
//
// [pmic.c] mt6328_VCAMA_voltages; LK mt_pmic.c lcm_Enable_HW(): VOSEL 0/1/2/3 = 1.5/1.8/2.5/2.8 V
STATIC CONST UINT32 mVcamaTable[] = { 1500000, 1800000, 2500000, 2800000 };

// [pmic.c] mt6328_VCN33_voltages
STATIC CONST UINT32 mVcn33Table[] = { 3300000, 3400000, 3500000, 3600000 };

// [pmic.c] mt6328_VEFUSE_voltages (see RISKS.md: mainline pads this table with three 0 entries)
STATIC CONST UINT32 mVefuseTable[] = { 1800000, 1900000, 2000000, 2100000, 2200000 };

// [pmic.c] mt6328_VSIM1_voltages (VSIM1 and VSIM2)
STATIC CONST UINT32 mVsimTable[] = { 1700000, 1800000, 1860000, 2760000, 3000000, 3100000 };

// [pmic.c] mt6328_VEMC33_voltages and mt6328_VMC_voltages
STATIC CONST UINT32 mVemcVmcTable[] = { 1800000, 2900000, 3000000, 3300000 };

// [pmic.c] mt6328_VMCH_voltages
STATIC CONST UINT32 mVmchTable[] = { 2900000, 3000000, 3300000 };

// [pmic.c] mt6328_VCAM_AF_voltages (VCAMAF, VIBR) and mt6328_VGP1_voltages;
// LK mt_pmic.c vibr_Enable_HW(): "0x5: 2.8V, 0x6: 3V, 0x7: 3.3V"
STATIC CONST UINT32 mVcamafVibrVgp1Table[] = {
  1200000, 1300000, 1500000, 1800000, 2000000, 2800000, 3000000, 3300000
};

// [pmic.c] mt6328_VCAMD_voltages
STATIC CONST UINT32 mVcamdTable[] = { 900000, 1000000, 1100000, 1200000, 1300000, 1500000 };

// [pmic.c] mt6328_VCAM_IO_voltages
STATIC CONST UINT32 mVcamioTable[] = { 1200000, 1300000, 1500000, 1800000 };

// [pmic.c] mt6328_VM_voltages
STATIC CONST UINT32 mVmTable[] = { 1240000, 1390000, 1540000 };







//
// Buck register blocks [mainline] mt6328_regulators[] / [upmu]:
//   VPROC   CON7 0x0482  CON9 0x0486  CON11 0x048A  CON12 0x048C  CON13 0x048E
//   VCORE1  CON7 0x060E  CON9 0x0612  CON11 0x0616  CON12 0x0618  CON13 0x061A
//   VSYS22  CON7 0x0636  CON9 0x063A  CON11 0x063E  CON12 0x0640  CON13 0x0642
//   VLTE    CON7 0x04D2  CON9 0x04D6  CON11 0x04DA  CON12 0x04DC  CON13 0x04DE
//   VPA     CON7 0x065E  CON9 0x0662  CON11 0x0666  CON12 0x0668  CON13 0x066A (VOSEL mask 0x3F)
// Voltage ranges [pmic.c] mtk_bucks[] / [mainline] buck_volt_range1..3.
//
// VPROC: the V168 kernel reads and writes VOSEL_ON (CON12) because that is what
// the vendor DVFS uses, and mirrors a new selector into CON11 and CON13 (see
// the PORT(v168) notes in mt6328-regulator.c).  This driver does the same, so
// VolReg (the register that is read back) is CON12 for VPROC.
//
STATIC CONST MT6328_REGULATOR mRegulators[] = {
  { "buck_vproc", Mt6328RegBuck, 0x0486, MT6328_BUCK_EN_MASK, MT6328_BUCK_QI_MASK, 0x048C, 0, 0x7F, 0x0482, 0x048C, 0x048E, 600000, 6250, 1393750, NULL, 0, FALSE },
  { "buck_vcore1", Mt6328RegBuck, 0x0612, MT6328_BUCK_EN_MASK, MT6328_BUCK_QI_MASK, 0x0616, 0, 0x7F, 0x060E, 0x0618, 0x0000, 600000, 6250, 1393750, NULL, 0, FALSE },
  { "buck_vsys22", Mt6328RegBuck, 0x063A, MT6328_BUCK_EN_MASK, MT6328_BUCK_QI_MASK, 0x063E, 0, 0x7F, 0x0636, 0x0640, 0x0000, 1200000, 6250, 1993750, NULL, 0, FALSE },
  { "buck_vlte", Mt6328RegBuck, 0x04D6, MT6328_BUCK_EN_MASK, MT6328_BUCK_QI_MASK, 0x04DA, 0, 0x7F, 0x04D2, 0x04DC, 0x0000, 600000, 6250, 1393750, NULL, 0, FALSE },
  { "buck_vpa", Mt6328RegBuck, 0x0662, MT6328_BUCK_EN_MASK, MT6328_BUCK_QI_MASK, 0x0666, 0, 0x3F, 0x065E, 0x0668, 0x0000, 500000, 50000, 3650000, NULL, 0, FALSE },

  { "ldo_vaux18", Mt6328RegLdoFixed, 0x0A06, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0, 0, 0, 0, 0, 0, 1800000, 0, 1800000, NULL, 0, FALSE },
  { "ldo_vtcxo_0", Mt6328RegLdoFixed, 0x0A00, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0, 0, 0, 0, 0, 0, 2800000, 0, 2800000, NULL, 0, FALSE },
  { "ldo_vtcxo_1", Mt6328RegLdoFixed, 0x0A02, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0, 0, 0, 0, 0, 0, 2800000, 0, 2800000, NULL, 0, FALSE },
  { "ldo_vaud28", Mt6328RegLdoFixed, 0x0A04, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0, 0, 0, 0, 0, 0, 2800000, 0, 2800000, NULL, 0, FALSE },
  { "ldo_vcn28", Mt6328RegLdoFixed, 0x0A0E, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0, 0, 0, 0, 0, 0, 2800000, 0, 2800000, NULL, 0, FALSE },
  { "ldo_vusb33", Mt6328RegLdoFixed, 0x0A1A, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0, 0, 0, 0, 0, 0, 3300000, 0, 3300000, NULL, 0, FALSE },
  { "ldo_vtref", Mt6328RegLdoFixed, 0x0A44, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0, 0, 0, 0, 0, 0, 1800000, 0, 1800000, NULL, 0, FALSE },
  { "ldo_vio28", Mt6328RegLdoFixed, 0x0A28, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0, 0, 0, 0, 0, 0, 2800000, 0, 2800000, NULL, 0, FALSE },
  { "ldo_vrf18_0", Mt6328RegLdoFixed, 0x0A08, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0, 0, 0, 0, 0, 0, 1825000, 0, 1825000, NULL, 0, FALSE },
  { "ldo_vio18", Mt6328RegLdoFixed, 0x0A36, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0, 0, 0, 0, 0, 0, 1800000, 0, 1800000, NULL, 0, FALSE },
  { "ldo_vcn18", Mt6328RegLdoFixed, 0x0A3A, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0, 0, 0, 0, 0, 0, 1800000, 0, 1800000, NULL, 0, FALSE },

  // EN VMCH_CON0 0x0A1C bit 1, VOSEL ADLDO_ANA_CON12 0x0A66 mask 0x3 shift 4 [upmu]
  { "ldo_vmch", Mt6328RegLdoTable, 0x0A1C, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A66, 4, 0x3, 0, 0, 0, mVmchTable[0], 0, mVmchTable[ARRAY_SIZE (mVmchTable) - 1], mVmchTable, ARRAY_SIZE (mVmchTable), FALSE },
  // EN VMC_CON0 0x0A20 bit 1, VOSEL DLDO_ANA_CON0 0x0A6A mask 0x3 shift 4 [upmu]
  { "ldo_vmc", Mt6328RegLdoTable, 0x0A20, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A6A, 4, 0x3, 0, 0, 0, mVemcVmcTable[0], 0, mVemcVmcTable[ARRAY_SIZE (mVemcVmcTable) - 1], mVemcVmcTable, ARRAY_SIZE (mVemcVmcTable), FALSE },
  // EN VEMC_3V3_CON0 0x0A24 bit 1, VOSEL ADLDO_ANA_CON11 0x0A64 mask 0x3 shift 4 [upmu]
  { "ldo_vemc_3v3", Mt6328RegLdoTable, 0x0A24, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A64, 4, 0x3, 0, 0, 0, mVemcVmcTable[0], 0, mVemcVmcTable[ARRAY_SIZE (mVemcVmcTable) - 1], mVemcVmcTable, ARRAY_SIZE (mVemcVmcTable), FALSE },
  { "ldo_vemc", Mt6328RegLdoTable, 0x0A24, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A64, 4, 0x3, 0, 0, 0, mVemcVmcTable[0], 0, mVemcVmcTable[ARRAY_SIZE (mVemcVmcTable) - 1], mVemcVmcTable, ARRAY_SIZE (mVemcVmcTable), FALSE },
  // EN VCAMA_CON0 0x0A0C bit 1, VOSEL ADLDO_ANA_CON5 0x0A58 mask 0x3 shift 4 [upmu]
  { "ldo_vcama", Mt6328RegLdoTable, 0x0A0C, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A58, 4, 0x3, 0, 0, 0, mVcamaTable[0], 0, mVcamaTable[ARRAY_SIZE (mVcamaTable) - 1], mVcamaTable, ARRAY_SIZE (mVcamaTable), FALSE },
  // EN VCN33_CON2 0x0A14 / VCN33_CON1 0x0A12 bit 1, VOSEL ADLDO_ANA_CON6 0x0A5A mask 0x7 shift 4 [upmu]
  { "ldo_vcn33_bt", Mt6328RegLdoTable, 0x0A14, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A5A, 4, 0x7, 0, 0, 0, mVcn33Table[0], 0, mVcn33Table[ARRAY_SIZE (mVcn33Table) - 1], mVcn33Table, ARRAY_SIZE (mVcn33Table), FALSE },
  { "ldo_vcn33_wifi", Mt6328RegLdoTable, 0x0A12, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A5A, 4, 0x7, 0, 0, 0, mVcn33Table[0], 0, mVcn33Table[ARRAY_SIZE (mVcn33Table) - 1], mVcn33Table, ARRAY_SIZE (mVcn33Table), FALSE },
  // EN VEFUSE_CON0 0x0A30 bit 1, VOSEL ADLDO_ANA_CON8 0x0A5E mask 0x7 shift 4 [upmu]
  { "ldo_vefuse", Mt6328RegLdoTable, 0x0A30, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A5E, 4, 0x7, 0, 0, 0, mVefuseTable[0], 0, mVefuseTable[ARRAY_SIZE (mVefuseTable) - 1], mVefuseTable, ARRAY_SIZE (mVefuseTable), FALSE },
  // EN VSIM1_CON0 0x0A32 / VSIM2_CON0 0x0A34 bit 1, VOSEL ADLDO_ANA_CON9 0x0A60 / CON10 0x0A62 [upmu]
  { "ldo_vsim1", Mt6328RegLdoTable, 0x0A32, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A60, 4, 0x7, 0, 0, 0, mVsimTable[0], 0, mVsimTable[ARRAY_SIZE (mVsimTable) - 1], mVsimTable, ARRAY_SIZE (mVsimTable), FALSE },
  { "ldo_vsim2", Mt6328RegLdoTable, 0x0A34, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A62, 4, 0x7, 0, 0, 0, mVsimTable[0], 0, mVsimTable[ARRAY_SIZE (mVsimTable) - 1], mVsimTable, ARRAY_SIZE (mVsimTable), FALSE },
  // EN VCAMAF_CON0 0x0A2A bit 1, VOSEL DLDO_ANA_CON1 0x0A6C mask 0x7 shift 4 [upmu]
  { "ldo_vcamaf", Mt6328RegLdoTable, 0x0A2A, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A6C, 4, 0x7, 0, 0, 0, mVcamafVibrVgp1Table[0], 0, mVcamafVibrVgp1Table[ARRAY_SIZE (mVcamafVibrVgp1Table) - 1], mVcamafVibrVgp1Table, ARRAY_SIZE (mVcamafVibrVgp1Table), FALSE },
  // EN VGP1_CON0 0x0A2C bit 1, VOSEL DLDO_ANA_CON4 0x0A72 mask 0x7 shift 4 [upmu]
  { "ldo_vgp1", Mt6328RegLdoTable, 0x0A2C, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A72, 4, 0x7, 0, 0, 0, mVcamafVibrVgp1Table[0], 0, mVcamafVibrVgp1Table[ARRAY_SIZE (mVcamafVibrVgp1Table) - 1], mVcamafVibrVgp1Table, ARRAY_SIZE (mVcamafVibrVgp1Table), FALSE },
  // EN VIBR_CON0 0x0A38 bit 1, VOSEL DLDO_ANA_CON2 0x0A6E mask 0x7 shift 4 [upmu]
  { "ldo_vibr", Mt6328RegLdoTable, 0x0A38, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A6E, 4, 0x7, 0, 0, 0, mVcamafVibrVgp1Table[0], 0, mVcamafVibrVgp1Table[ARRAY_SIZE (mVcamafVibrVgp1Table) - 1], mVcamafVibrVgp1Table, ARRAY_SIZE (mVcamafVibrVgp1Table), FALSE },
  // EN VCAM_CON0 0x0A3C bit 1 (VCAMD), VOSEL SLDO_ANA_CON2 0x0A7A mask 0x7 shift 4 [upmu]
  { "ldo_vcamd", Mt6328RegLdoTable, 0x0A3C, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A7A, 4, 0x7, 0, 0, 0, mVcamdTable[0], 0, mVcamdTable[ARRAY_SIZE (mVcamdTable) - 1], mVcamdTable, ARRAY_SIZE (mVcamdTable), FALSE },
  // EN VCAMIO_CON0 0x0A3E bit 1, VOSEL SLDO_ANA_CON7 0x0A84 mask 0x3 shift 4 [upmu]
  { "ldo_vcamio", Mt6328RegLdoTable, 0x0A3E, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A84, 4, 0x3, 0, 0, 0, mVcamioTable[0], 0, mVcamioTable[ARRAY_SIZE (mVcamioTable) - 1], mVcamioTable, ARRAY_SIZE (mVcamioTable), FALSE },
  // EN VM_CON0 0x0A46 bit 1, VOSEL SLDO_ANA_CON0 0x0A76 mask 0x3 shift 0 [upmu]
  { "ldo_vm", Mt6328RegLdoTable, 0x0A46, MT6328_LDO_EN_MASK, MT6328_LDO_QI_MASK, 0x0A76, 0, 0x3, 0, 0, 0, mVmTable[0], 0, mVmTable[ARRAY_SIZE (mVmTable) - 1], mVmTable, ARRAY_SIZE (mVmTable), FALSE },

  // VSRAM: EN LDO_VSRAM_CON0 0x0A40 bit 1 [upmu] MT6328_PMIC_RG_VSRAM_EN_*,
  // VOSEL SLDO_ANA_CON9 0x0A88 mask 0x7F [upmu] MT6328_PMIC_RG_VSRAM_VOSEL_*,
  // 700000 + 6250 * sel, 700000..1493750 [pmic.c] PMIC_LDO_GEN2(VSRAM, ...).
  // The rail tracks VPROC in hardware, so it is read only here.
  {
    .Name = "ldo_vsram", .Type = Mt6328RegLdoLinear, .EnReg = 0x0A40, .EnMask = MT6328_LDO_EN_MASK,
    .QiMask = MT6328_LDO_QI_MASK, .VolReg = 0x0A88, .VolShift = 0, .VolMask = 0x7F,
    .VolMin = 700000, .VolStep = 6250, .VolMax = 1493750, .VolReadOnly = TRUE
  },
};

STATIC MTK_PMIC_WRAPPER_PROTOCOL *mPmicWrapper = NULL;

/**
  Find a regulator descriptor by its protocol name.
**/
STATIC
CONST MT6328_REGULATOR *
FindRegulator (
  IN CONST CHAR8 *Name
  )
{
  UINTN Index;

  if (Name == NULL) {
    return NULL;
  }

  for (Index = 0; Index < ARRAY_SIZE (mRegulators); Index++) {
    if (AsciiStrCmp (mRegulators[Index].Name, Name) == 0) {
      return &mRegulators[Index];
    }
  }

  return NULL;
}

/**
  Change one field of a PMIC register (read, mask, write).
**/
STATIC
VOID
RegUpdate (
  IN UINT16 Address,
  IN UINT16 Mask,
  IN UINT16 Value
  )
{
  UINT16 Reg;

  mPmicWrapper->Read (Address, &Reg);
  Reg    = (UINT16)((Reg & ~Mask) | (Value & Mask));
  mPmicWrapper->Write (Address, Reg);
}

/**
  Read the voltage selector of a buck.

  CON7 bit 1 (VOSEL_CTRL) tells whether the hardware follows VOSEL_ON (CON12)
  instead of the plain VOSEL register [mainline] mt6328_set_buck_vosel_reg().
**/
STATIC
UINT16
BuckVselRegister (
  IN CONST MT6328_REGULATOR *Regulator
  )
{
  UINT16 Ctrl;

  if (Regulator->VolCtrlReg != 0) {
    mPmicWrapper->Read (Regulator->VolCtrlReg, &Ctrl);
    if ((Ctrl & MT6328_BUCK_VOSEL_CTRL_MASK) != 0) {
      return Regulator->VolOnReg;
    }
  }

  return Regulator->VolReg;
}

/**
  Protocol member: is the power key pressed?
  TOPSTATUS bit 1 is the debounced level: 1 = released, 0 = pressed.
**/
STATIC
VOID
EFIAPI
PowerButtonPressed (
  OUT BOOLEAN *Pressed
  )
{
  UINT16 Value;

  if (Pressed == NULL) {
    return;
  }

  mPmicWrapper->Read (MT6328_TOPSTATUS, &Value);
  *Pressed = ((Value & MT6328_TOPSTATUS_PWRKEY) == 0) ? TRUE : FALSE;
}

/**
  Protocol member: is the PMIC home key pressed?
  TOPSTATUS bit 2 is the debounced level: 1 = released, 0 = pressed.
**/
STATIC
VOID
EFIAPI
HomeButtonPressed (
  OUT BOOLEAN *Pressed
  )
{
  UINT16 Value;

  if (Pressed == NULL) {
    return;
  }

  mPmicWrapper->Read (MT6328_TOPSTATUS, &Value);
  *Pressed = ((Value & MT6328_TOPSTATUS_HOMEKEY) == 0) ? TRUE : FALSE;
}

/**
  Protocol member: enable or disable a regulator.
**/
STATIC
EFI_STATUS
EFIAPI
RegulatorSetEnable (
  IN CONST CHAR8 *Name,
  IN BOOLEAN     Enable
  )
{
  CONST MT6328_REGULATOR *Regulator = FindRegulator (Name);

  if (Regulator == NULL) {
    DEBUG ((DEBUG_ERROR, "MT6328: unknown regulator \"%a\"\n", Name));
    return EFI_INVALID_PARAMETER;
  }

  RegUpdate (Regulator->EnReg, Regulator->EnMask, Enable ? Regulator->EnMask : 0);
  return EFI_SUCCESS;
}

/**
  Protocol member: read the enable request of a regulator.
**/
STATIC
EFI_STATUS
EFIAPI
RegulatorIsEnabled (
  IN  CONST CHAR8 *Name,
  OUT BOOLEAN     *Enabled
  )
{
  UINT16                 Value;
  CONST MT6328_REGULATOR *Regulator = FindRegulator (Name);

  if (Regulator == NULL) {
    DEBUG ((DEBUG_ERROR, "MT6328: unknown regulator \"%a\"\n", Name));
    return EFI_INVALID_PARAMETER;
  }

  if (Enabled == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  mPmicWrapper->Read (Regulator->EnReg, &Value);
  *Enabled = ((Value & Regulator->EnMask) != 0) ? TRUE : FALSE;
  return EFI_SUCCESS;
}

/**
  Protocol member: set the voltage of a regulator (uV).

  Table LDOs accept exactly the listed voltages, linear regulators and bucks
  accept anything in [Min, Max] and pick the nearest step.  Fixed LDOs only
  accept their own voltage.
**/
STATIC
EFI_STATUS
EFIAPI
RegulatorSetVoltage (
  IN CONST CHAR8 *Name,
  IN UINT32     Voltage
  )
{
  UINTN                  Index;
  UINT32                 Selector;
  CONST MT6328_REGULATOR *Regulator = FindRegulator (Name);

  if (Regulator == NULL) {
    DEBUG ((DEBUG_ERROR, "MT6328: unknown regulator \"%a\"\n", Name));
    return EFI_INVALID_PARAMETER;
  }

  if (Regulator->VolReadOnly) {
    DEBUG ((DEBUG_ERROR, "MT6328: voltage of \"%a\" is read only\n", Name));
    return EFI_UNSUPPORTED;
  }

  switch (Regulator->Type) {
  case Mt6328RegLdoFixed:
    if (Voltage != Regulator->VolMin) {
      return EFI_UNSUPPORTED;
    }

    return EFI_SUCCESS;

  case Mt6328RegLdoTable:
    for (Index = 0; Index < Regulator->VolTableLen; Index++) {
      if (Regulator->VolTable[Index] == Voltage) {
        RegUpdate (
          Regulator->VolReg,
          (UINT16)(Regulator->VolMask << Regulator->VolShift),
          (UINT16)((UINT16)Index << Regulator->VolShift)
          );
        return EFI_SUCCESS;
      }
    }

    DEBUG ((DEBUG_ERROR, "MT6328: %d uV is not a voltage of \"%a\"\n", (UINTN)Voltage, Name));
    return EFI_INVALID_PARAMETER;

  case Mt6328RegLdoLinear:
    return EFI_UNSUPPORTED;

  case Mt6328RegBuck:
    // Clamp to the supported range, then take the nearest step.
    if (Voltage < Regulator->VolMin) {
      Voltage = Regulator->VolMin;
    } else if (Voltage > Regulator->VolMax) {
      Voltage = Regulator->VolMax;
    }

    Selector = (Voltage - Regulator->VolMin + Regulator->VolStep / 2) / Regulator->VolStep;
    Selector &= Regulator->VolMask;

    if (Regulator->VolSleepReg != 0) {
      // VPROC: write every selector so the rail follows whichever one the PMIC uses.
      RegUpdate (Regulator->VolReg, Regulator->VolMask, (UINT16)Selector);
      RegUpdate (Regulator->VolOnReg, Regulator->VolMask, (UINT16)Selector);
      RegUpdate (Regulator->VolSleepReg, Regulator->VolMask, (UINT16)Selector);
    } else {
      RegUpdate (BuckVselRegister (Regulator), Regulator->VolMask, (UINT16)Selector);
    }

    return EFI_SUCCESS;

  default:
    return EFI_INVALID_PARAMETER;
  }
}

/**
  Protocol member: read the voltage of a regulator (uV).
**/
STATIC
EFI_STATUS
EFIAPI
RegulatorGetVoltage (
  IN  CONST CHAR8 *Name,
  OUT UINT32     *Voltage
  )
{
  UINT16                 Value;
  CONST MT6328_REGULATOR *Regulator = FindRegulator (Name);

  if (Regulator == NULL) {
    DEBUG ((DEBUG_ERROR, "MT6328: unknown regulator \"%a\"\n", Name));
    return EFI_INVALID_PARAMETER;
  }

  if (Voltage == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  switch (Regulator->Type) {
  case Mt6328RegLdoFixed:
    *Voltage = Regulator->VolMin;
    return EFI_SUCCESS;

  case Mt6328RegLdoTable:
    mPmicWrapper->Read (Regulator->VolReg, &Value);
    Value = (UINT16)((Value >> Regulator->VolShift) & Regulator->VolMask);
    if (Value >= Regulator->VolTableLen) {
      DEBUG ((DEBUG_ERROR, "MT6328: \"%a\" has selector %d\n", Name, (UINTN)Value));
      return EFI_DEVICE_ERROR;
    }

    *Voltage = Regulator->VolTable[Value];
    return EFI_SUCCESS;

  case Mt6328RegLdoLinear:
  case Mt6328RegBuck:
    mPmicWrapper->Read (BuckVselRegister (Regulator), &Value);
    Value = (UINT16)((Value >> Regulator->VolShift) & Regulator->VolMask);
    *Voltage = Regulator->VolMin + Value * Regulator->VolStep;
    return EFI_SUCCESS;

  default:
    return EFI_INVALID_PARAMETER;
  }
}

STATIC MTK_PMIC_PROTOCOL mPmic = {
  PowerButtonPressed,
  HomeButtonPressed,
  RegulatorSetEnable,
  RegulatorIsEnabled,
  RegulatorSetVoltage,
  RegulatorGetVoltage
};

EFI_STATUS
EFIAPI
InitMt6328Pmic (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE *SystemTable
  )
{
  EFI_STATUS Status;
  UINT16     ChipId;

  (VOID)SystemTable;

  Status = gBS->LocateProtocol (&gMediaTekPmicWrapperProtocolGuid, NULL, (VOID **)&mPmicWrapper);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "MT6328: PMIC wrapper protocol missing (%r)\n", Status));
    return Status;
  }

  ChipId = 0;
  mPmicWrapper->Read (MT6328_SWCID, &ChipId);
  DEBUG ((DEBUG_INFO, "MT6328: SWCID 0x%04x (E1=0x2810 E2=0x2820 E3=0x2830)\n", (UINTN)ChipId));

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &ImageHandle,
                  &gMediaTekPmicProtocolGuid,
                  &mPmic,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "MT6328: failed to install PMIC protocol (%r)\n", Status));
    return Status;
  }

  return EFI_SUCCESS;
}
