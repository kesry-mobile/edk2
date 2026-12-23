/** @file
  NCP1854 switching charger on V168 (MT6735T): control of the OTG 5 V boost
  over I2C1.  See Ncp1854Lib.c and FACTS.md for the register sources.
**/

#ifndef __NCP1854_LIB_H__
#define __NCP1854_LIB_H__

#include <Uefi/UefiBaseType.h>

///
/// 7-bit I2C address of the charger (mt6735-v168-min.dts, charger@36 on I2C1).
///
#define NCP1854_I2C_ADDRESS  0x36

/**
  Turn the charger's reverse boost - the 5 V supply for a device plugged into
  the USB port - on or off.

  The charger and the boost are mutually exclusive: enabling the boost first
  stops charging (CTRL1.CHG_EN = 0) and then starts the boost (CTRL1.OTG_EN =
  1); disabling it clears OTG_EN and sets CHG_EN back to 1, the state LK
  leaves behind.  Every write is a read-modify-write of CTRL1 that leaves all
  other bits alone and never writes REG_RST, and each one is read back and
  checked.  I2C1 is initialised with Mt6735I2cInit() on the first call.

  After the boost is switched on the charger's state machine is polled until
  it reports an OTG state; this fails when VBUS is already present (a charger
  is plugged in), in which case the boost cannot run.

  @param[in] Enable  TRUE to supply 5 V on the USB port, FALSE to stop.

  @retval EFI_SUCCESS        The charger reports an OTG state (TRUE), or the
                             boost is off and charging enabled again (FALSE).
  @retval EFI_DEVICE_ERROR   The charger did not keep the written value,
                             reported an OTG fault, or did not acknowledge on
                             I2C (no chip / bus problem).
  @retval EFI_TIMEOUT        The charger did not enter an OTG state in time
                             (most likely VBUS present), or the I2C controller
                             timed out.
  @return                    Other errors of Mt6735I2cInit(): EFI_UNSUPPORTED or
                             EFI_TIMEOUT when the controller clock gate did not
                             turn on.
**/
EFI_STATUS
EFIAPI
Ncp1854EnableOtg (
  IN BOOLEAN  Enable
  );

#endif // __NCP1854_LIB_H__
