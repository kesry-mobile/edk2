/** @file
  MT6735 (MT6735T, V168) I2C controller: programmed I/O, polled, base library.

  The driver talks to the I2C IP directly (mt_i2c_regs_v1 register map of the
  Linux i2c-mt65xx driver).  It uses neither DMA nor interrupts: every byte goes
  through the 8-byte FIFO and every wait is a bounded poll.  See Mt6735I2cLib.c
  and FACTS.md next to it for the register sources.
**/

#ifndef __MT6735_I2C_LIB_H__
#define __MT6735_I2C_LIB_H__

#include <Uefi/UefiBaseType.h>

///
/// Controller base addresses of MT6735 (mt6735.dtsi i2c0..i2c3 nodes).
///
#define MT6735_I2C0_BASE  0x11007000
#define MT6735_I2C1_BASE  0x11008000
#define MT6735_I2C2_BASE  0x11009000
#define MT6735_I2C3_BASE  0x1100F000

///
/// SCL frequency Mt6735I2cInit() programs (I2C standard mode; the NCP1854 on
/// V168 is addressed by Linux and LK at 100 kHz as well).
///
#define MT6735_I2C_TARGET_SCLK_HZ  100000

///
/// Largest WriteSize / ReadSize accepted in PIO mode.  Both FIFOs of the
/// controller are 8 bytes deep and this driver never drains them mid-transfer.
///
#define MT6735_I2C_PIO_MAX_BYTES  8

///
/// Divider input clock of I2C1 as LK leaves it on V168: axi_sel (mainpll/5 =
/// 218.4 MHz) / clock-div 16.  See FACTS.md "clock".
///
#define MT6735_I2C1_MODULE_CLOCK_HZ  13650000

/**
  Bring one MT6735 I2C controller up for PIO polling.

  Enables the controller's pericfg clock gate, muxes its SCL/SDA pins to the
  I2C function (pull, drive and direction settings are left as LK set them),
  recovers the bus if SDA is stuck low, soft-resets the controller and
  programs it for 100 kHz from the given module clock.

  @param[in] ControllerBase  One of MT6735_I2Cx_BASE.
  @param[in] BusClockHz       Frequency in Hz of the clock entering the I2C
                              timing divider, i.e. the "main" clock of the
                              controller already divided by its fixed clock-div
                              (16 on MT6735).  MT6735_I2C1_MODULE_CLOCK_HZ for
                              I2C1 on V168.

  @retval EFI_SUCCESS            The controller is ready for Mt6735I2cWriteRead().
  @retval EFI_UNSUPPORTED        ControllerBase is not an MT6735 I2C controller,
                                 or BusClockHz cannot be divided to 100 kHz.
  @retval EFI_INVALID_PARAMETER  BusClockHz is 0.
  @retval EFI_TIMEOUT            The pericfg clock gate did not turn on.
**/
EFI_STATUS
Mt6735I2cInit (
  IN UINTN  ControllerBase,
  IN UINTN  BusClockHz
  );

/**
  Run one I2C transaction on a controller prepared with Mt6735I2cInit().

  Three shapes, selected by the sizes:
    - WriteSize > 0, ReadSize == 0: write, then STOP.
    - WriteSize == 0, ReadSize > 0: read (address with R/W# = 1), then STOP.
    - both > 0: write, then REPEATED START and read (one combined transaction
      with no STOP in between), then STOP.  This is the usual "write register
      address, read register" access.
  Every wait is polled with a timeout, ACK errors are detected, and the status
  register is cleared before returning.  After an error the controller is
  soft-reset and reprogrammed so that the next call starts from a known state.

  @param[in]  ControllerBase  One of MT6735_I2Cx_BASE; Mt6735I2cInit() must have
                              succeeded for it.
  @param[in]  SlaveAddress7   7-bit slave address (0x08..0x77).
  @param[in]  WriteBuffer     Bytes to send after the address.  OPTIONAL.
  @param[in]  WriteSize       Number of bytes in WriteBuffer, at most
                              MT6735_I2C_PIO_MAX_BYTES.
  @param[out] ReadBuffer      Where the received bytes are stored.  OPTIONAL.
  @param[in]  ReadSize        Number of bytes to receive, at most
                              MT6735_I2C_PIO_MAX_BYTES.

  @retval EFI_SUCCESS            The transaction completed.
  @retval EFI_NOT_READY          Mt6735I2cInit() has not succeeded for this
                                 controller.
  @retval EFI_UNSUPPORTED        ControllerBase is not an MT6735 I2C controller.
  @retval EFI_INVALID_PARAMETER  A size is 0 for both buffers, exceeds
                                 MT6735_I2C_PIO_MAX_BYTES, or has no buffer.
  @retval EFI_DEVICE_ERROR      The slave did not acknowledge (ACKERR /
                                NACKERR), arbitration was lost, or fewer bytes
                                than requested arrived.
  @retval EFI_TIMEOUT           The controller did not finish in time (bus
                                stuck, slave holding SCL/SDA, wrong clock).
**/
EFI_STATUS
Mt6735I2cWriteRead (
  IN UINTN       ControllerBase,
  IN UINT8       SlaveAddress7,
  IN CONST UINT8 *WriteBuffer OPTIONAL,
  IN UINTN       WriteSize,
  OUT UINT8      *ReadBuffer OPTIONAL,
  IN UINTN       ReadSize
  );

#endif // __MT6735_I2C_LIB_H__
