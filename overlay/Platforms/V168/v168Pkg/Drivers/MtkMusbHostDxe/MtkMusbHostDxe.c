/** @file
  MtkMusbHostDxe.c

  Host controller driver for the MediaTek MT6735 / MT6737T (V168) MUSB
  (Mentor Graphics Inventra) dual-role controller.  It installs
  EFI_USB2_HC_PROTOCOL so that the stock UsbBusDxe / UsbKbDxe /
  UsbMassStorageDxe stack can enumerate a USB keyboard or a mass storage
  device on the OTG port.

  Design summary (details and sources in DESIGN.md):

    - Polled operation, no interrupts.  The controller's interrupt line is
      masked at the MediaTek wrapper (L1INTM = 0); the status registers are
      polled instead.  All waits use gBS->Stall() with a time budget.
    - PIO only, no DMA: data moves through the per-endpoint FIFO at
      0x20 + 4 * ep with 32/16/8-bit accesses.
    - Indexed register model (INDEX register + bank at 0x10), as the vendor
      MT6735 code does.
    - Single root port; high-speed, full-speed and low-speed devices.
    - Control, bulk and interrupt transfers.  Isochronous transfers return
      EFI_UNSUPPORTED.
    - EP1 carries synchronous bulk (and synchronous interrupt) transfers,
      EP2..EP8 are handed out to asynchronous interrupt pipes (keyboard).

  The register sequences follow the Linux MUSB host driver
  (drivers/usb/musb/musb_host.c, musb_core.c, mediatek.c of the V168 tree),
  the MediaTek kernel 3.10 driver for MT6735 and U-Boot's musb-new driver.
  They were re-implemented for EDK2; no GPL code is copied.

  Copyright (c) 2026, V168 port contributors
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <IndustryStandard/Usb.h>
#include <Library/Ncp1854Lib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/Usb2HostController.h>

#include "MtkMusbRegs.h"

#define MTKMUSB_HC_DEVICE_PATH_GUID  \
  { 0x8A4B2E0C, 0x5F6D, 0x4B7E, { 0x9C, 0x1F, 0x3E, 0x2A, 0x7D, 0x48, 0xB5, 0xC6 } }

typedef struct {
  VENDOR_DEVICE_PATH          Vendor;
  EFI_DEVICE_PATH_PROTOCOL    End;
} MTKMUSB_HC_DEVICE_PATH;

STATIC CONST MTKMUSB_HC_DEVICE_PATH  mMtkMusbDevicePath = {
  {
    { HARDWARE_DEVICE_PATH,          HW_VENDOR_DP,
      { sizeof (VENDOR_DEVICE_PATH), 0 } },
    MTKMUSB_HC_DEVICE_PATH_GUID
  },
  { END_DEVICE_PATH_TYPE,           END_ENTIRE_DEVICE_PATH_SUBTYPE,
    { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

#define MTKMUSB_HC_SIGNATURE       SIGNATURE_32 ('M', 'T', 'U', 'H')
#define MTKMUSB_HC_FROM_THIS(a)    CR (a, MTKMUSB_HC_DEV, Usb2Hc, MTKMUSB_HC_SIGNATURE)
#define MTKMUSB_ASYNC_SIGNATURE    SIGNATURE_32 ('M', 'T', 'U', 'A')
#define MTKMUSB_ASYNC_FROM_NODE(a) CR (a, MTKMUSB_ASYNC_INT, Link, MTKMUSB_ASYNC_SIGNATURE)

//
// Every operation runs at TPL_NOTIFY so that the asynchronous poll timer
// (also TPL_NOTIFY) cannot run in the middle of a synchronous transfer.
//
#define MTKMUSB_TPL                      TPL_NOTIFY

#define MTKMUSB_POLL_US                 50          // polling period inside wait loops
#define MTKMUSB_DEFAULT_TIMEOUT_US      (1000 * 1000)
#define MTKMUSB_ASYNC_POLL_INTERVAL_MS  1           // same as EhciDxe
#define MTKMUSB_HOST_LATCH_TIMEOUT_US   (600 * 1000)
#define MTKMUSB_VBUS_VALID_TIMEOUT_US   (300 * 1000)
#define MTKMUSB_HOST_ATTEMPTS           3
#define MTKMUSB_TX_FLUSH_RETRIES        1000
#define MTKMUSB_VBUS_RISE_DELAY_US      (100 * 1000)
#define MTKMUSB_RESET_RECOVERY_US       (50 * 1000)
#define MTKMUSB_RESET_RECOVERY_LS_US    (200 * 1000)

//
// Memory region names of the V168 memory map.
//
#define MTKMUSB_REGION_USB    "USB Controller"
#define MTKMUSB_REGION_PHY    "USB PHY"
#define MTKMUSB_REGION_PERI   "Pericfg"
#define MTKMUSB_REGION_PIO    "Pinctrl"

///
/// One asynchronous interrupt transfer.
///
typedef struct {
  UINT32                               Signature;
  LIST_ENTRY                           Link;
  UINT8                                DeviceAddress;
  UINT8                                EndPointAddress;
  UINT8                                DeviceSpeed;
  UINTN                                MaxPacket;
  UINTN                                Capacity;      // size of Data
  UINTN                                PollingInterval;
  EFI_USB2_HC_TRANSACTION_TRANSLATOR   Translator;
  EFI_ASYNC_USB_TRANSFER_CALLBACK      Callback;
  VOID                                 *Context;
  VOID                                 *Data;
  UINT8                                HwEp;
  BOOLEAN                              IsIn;
  BOOLEAN                              Faulted;       // error reported, waiting for cancel
} MTKMUSB_ASYNC_INT;

///
/// Driver private data.
///
typedef struct {
  UINT32                 Signature;
  EFI_USB2_HC_PROTOCOL   Usb2Hc;
  EFI_HANDLE             Handle;
  EFI_EVENT              PollTimer;
  EFI_EVENT              ExitBootServicesEvent;

  //
  // Register bases
  //
  UINTN                  MusbBase;
  UINTN                  PhyBase;
  UINTN                  PericfgBase;
  UINTN                  PioBase;

  //
  // Controller state
  //
  BOOLEAN                HostStarted;        // DEVCTL.HM latched
  BOOLEAN                VbusBoostOn;        // NCP1854 OTG boost was switched on by us
  UINT8                  HwEpCount;          // EP0..HwEpCount-1 usable
  UINT16                 EpMask;             // INTRTXE / INTRRXE mask
  UINT16                 EpTxMaxPacket[MTKMUSB_EP_COUNT];
  UINT16                 EpRxMaxPacket[MTKMUSB_EP_COUNT];

  //
  // Root hub port (the only one)
  //
  UINT16                 PortStatus;
  UINT16                 PortChange;
  BOOLEAN                DeviceLowSpeed;
  BOOLEAN                DeviceHighSpeed;
  UINT32                 BabbleCount;
  UINT32                 VbusErrorCount;

  //
  // Asynchronous interrupt transfers
  //
  LIST_ENTRY             AsyncList;
  UINT16                 AsyncEpInUse;       // bit n = hardware EP n taken by an async pipe
  UINT8                  *PacketBuffer;      // MTKMUSB_FIFO_PACKET_MAX bytes of staging memory
} MTKMUSB_HC_DEV;

//
// ---------------------------------------------------------------------------
// Register access
// ---------------------------------------------------------------------------
//

STATIC
UINT8
MusbRead8 (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN UINTN                 Offset
  )
{
  return MmioRead8 (Hc->MusbBase + Offset);
}

STATIC
UINT16
MusbRead16 (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN UINTN                 Offset
  )
{
  return MmioRead16 (Hc->MusbBase + Offset);
}

STATIC
VOID
MusbWrite8 (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN UINTN                 Offset,
  IN UINT8                 Value
  )
{
  MmioWrite8 (Hc->MusbBase + Offset, Value);
}

STATIC
VOID
MusbWrite16 (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN UINTN                 Offset,
  IN UINT16                Value
  )
{
  MmioWrite16 (Hc->MusbBase + Offset, Value);
}

//
// 32-bit register write (MediaTek wrapper registers such as L1INTM are 32 bit).
//
STATIC
VOID
MusbWrite32 (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN UINTN                 Offset,
  IN UINT32                Value
  )
{
  MmioWrite32 (Hc->MusbBase + Offset, Value);
}

//
// Indexed model: every endpoint register access selects the endpoint first.
// The driver is single threaded (TPL_NOTIFY), so INDEX cannot change behind
// our back.
//
STATIC
VOID
MusbEpSelect (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN UINTN                 Ep
  )
{
  MusbWrite8 (Hc, MUSB_INDEX, (UINT8)Ep);
}

STATIC
UINT8
MusbEpRead8 (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN UINTN                 Ep,
  IN UINTN                 Offset
  )
{
  MusbEpSelect (Hc, Ep);
  return MusbRead8 (Hc, MUSB_EP_REG_BASE + Offset);
}

STATIC
UINT16
MusbEpRead16 (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN UINTN                 Ep,
  IN UINTN                 Offset
  )
{
  MusbEpSelect (Hc, Ep);
  return MusbRead16 (Hc, MUSB_EP_REG_BASE + Offset);
}

STATIC
VOID
MusbEpWrite8 (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN UINTN                 Ep,
  IN UINTN                 Offset,
  IN UINT8                 Value
  )
{
  MusbEpSelect (Hc, Ep);
  MusbWrite8 (Hc, MUSB_EP_REG_BASE + Offset, Value);
}

STATIC
VOID
MusbEpWrite16 (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN UINTN                 Ep,
  IN UINTN                 Offset,
  IN UINT16                Value
  )
{
  MusbEpSelect (Hc, Ep);
  MusbWrite16 (Hc, MUSB_EP_REG_BASE + Offset, Value);
}

//
// ---------------------------------------------------------------------------
// FIFO access (PIO)
// ---------------------------------------------------------------------------
//
// 32-bit accesses are used while the buffer and the remaining length are
// aligned for them, then 16-bit, then bytes (the Linux default FIFO
// routines do the same).  CopyMem() keeps the compiler from seeing
// type-punned pointer dereferences.
//

STATIC
VOID
MusbFifoWrite (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN UINTN                 Ep,
  IN CONST VOID            *Data,
  IN UINTN                 Length
  )
{
  CONST UINT8  *Buf;
  UINTN        Fifo;
  UINTN        Idx;
  UINT32       Value32;
  UINT16       Value16;

  Buf  = Data;
  Fifo = Hc->MusbBase + MUSB_FIFO_OFFSET (Ep);
  Idx  = 0;

  while ((Length - Idx >= sizeof (Value32)) && ((((UINTN)Buf + Idx) & (sizeof (Value32) - 1)) == 0)) {
    CopyMem (&Value32, Buf + Idx, sizeof (Value32));
    MmioWrite32 (Fifo, Value32);
    Idx += sizeof (Value32);
  }

  while ((Length - Idx >= sizeof (Value16)) && ((((UINTN)Buf + Idx) & (sizeof (Value16) - 1)) == 0)) {
    CopyMem (&Value16, Buf + Idx, sizeof (Value16));
    MmioWrite16 (Fifo, Value16);
    Idx += sizeof (Value16);
  }

  while (Idx < Length) {
    MmioWrite8 (Fifo, Buf[Idx]);
    Idx++;
  }
}

STATIC
VOID
MusbFifoRead (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN UINTN                 Ep,
  OUT VOID                 *Data,
  IN UINTN                 Length
  )
{
  UINT8   *Buf;
  UINTN   Fifo;
  UINTN   Idx;
  UINT32  Value32;
  UINT16  Value16;

  Buf  = Data;
  Fifo = Hc->MusbBase + MUSB_FIFO_OFFSET (Ep);
  Idx  = 0;

  while ((Length - Idx >= sizeof (Value32)) && ((((UINTN)Buf + Idx) & (sizeof (Value32) - 1)) == 0)) {
    Value32 = MmioRead32 (Fifo);
    CopyMem (Buf + Idx, &Value32, sizeof (Value32));
    Idx += sizeof (Value32);
  }

  while ((Length - Idx >= sizeof (Value16)) && ((((UINTN)Buf + Idx) & (sizeof (Value16) - 1)) == 0)) {
    Value16 = MmioRead16 (Fifo);
    CopyMem (Buf + Idx, &Value16, sizeof (Value16));
    Idx += sizeof (Value16);
  }

  while (Idx < Length) {
    Buf[Idx] = MmioRead8 (Fifo);
    Idx++;
  }
}

//
// Discard Count bytes from an endpoint FIFO.
//
STATIC
VOID
MusbFifoDiscard (
  IN OUT MTKMUSB_HC_DEV  *Hc,
  IN UINTN               Ep,
  IN UINTN               Count
  )
{
  UINTN  Chunk;

  while (Count > 0) {
    Chunk = (Count > MTKMUSB_FIFO_PACKET_MAX) ? MTKMUSB_FIFO_PACKET_MAX : Count;
    MusbFifoRead (Hc, Ep, Hc->PacketBuffer, Chunk);
    Count -= Chunk;
  }
}

//
// ---------------------------------------------------------------------------
// Bus events (polled) and root hub port state
// ---------------------------------------------------------------------------
//

//
// Read and acknowledge the interrupt status registers and fold the port
// related events into the emulated root hub port.  Polled equivalent of
// musb_stage0_irq() / musb_handle_intr_connect() / musb_handle_intr_disconnect().
//
STATIC
VOID
MusbHandleEvents (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  UINT8   IntUsb;
  UINT16  IntEp;
  UINT8   Devctl;

  IntUsb = MusbRead8 (Hc, MUSB_INTRUSB);
  if (IntUsb != 0) {
    MusbWrite8 (Hc, MUSB_INTRUSB, IntUsb);      // write 1 to clear
  }

  IntEp = MusbRead16 (Hc, MUSB_INTRTX);
  if (IntEp != 0) {
    MusbWrite16 (Hc, MUSB_INTRTX, IntEp);
  }

  IntEp = MusbRead16 (Hc, MUSB_INTRRX);
  if (IntEp != 0) {
    MusbWrite16 (Hc, MUSB_INTRRX, IntEp);
  }

  if (IntUsb == 0) {
    return;
  }

  Devctl = MusbRead8 (Hc, MUSB_DEVCTL);

  if ((IntUsb & MUSB_INTR_CONNECT) != 0) {
    //
    // The speed is only a guess until the port has been reset.
    //
    Hc->PortStatus     |= USB_PORT_STAT_CONNECTION;
    Hc->PortChange     |= USB_PORT_STAT_C_CONNECTION;
    Hc->DeviceLowSpeed  = ((Devctl & MUSB_DEVCTL_LSDEV) != 0);
    Hc->DeviceHighSpeed = FALSE;
  }

  if ((IntUsb & MUSB_INTR_DISCONNECT) != 0) {
    if ((Hc->PortStatus & USB_PORT_STAT_ENABLE) != 0) {
      Hc->PortChange |= USB_PORT_STAT_C_ENABLE;
    }

    Hc->PortStatus &= (UINT16)~(USB_PORT_STAT_CONNECTION | USB_PORT_STAT_ENABLE |
                               USB_PORT_STAT_SUSPEND | USB_PORT_STAT_LOW_SPEED | USB_PORT_STAT_HIGH_SPEED);
    Hc->PortChange     |= USB_PORT_STAT_C_CONNECTION;
    Hc->DeviceLowSpeed  = FALSE;
    Hc->DeviceHighSpeed = FALSE;
  }

  if ((IntUsb & MUSB_INTR_BABBLE) != 0) {
    Hc->BabbleCount++;
  }

  if ((IntUsb & MUSB_INTR_VBUSERROR) != 0) {
    Hc->VbusErrorCount++;
  }

  if ((IntUsb & (MUSB_INTR_SUSPEND | MUSB_INTR_RESUME)) != 0) {
    //
    // Suspend / resume of the attached device: report it as a change the
    // way a hub does; nothing else is done with it.
    //
    if ((IntUsb & MUSB_INTR_SUSPEND) != 0) {
      Hc->PortStatus |= USB_PORT_STAT_SUSPEND;
    } else {
      Hc->PortStatus &= (UINT16)~USB_PORT_STAT_SUSPEND;
    }

    Hc->PortChange |= USB_PORT_STAT_C_SUSPEND;
  }
}

//
// The CONNECT interrupt is the primary connection indicator.  As a safety
// net (a device attached before the session started, whose connect event was
// consumed elsewhere) also look at DEVCTL: FSDEV or LSDEV set means a device
// pulls up D+ or D-.  Only connections are inferred this way; a disconnect
// always comes from the DISCONNECT interrupt because the speed bits read as
// zero while a bus reset is driven.
//
STATIC
VOID
MusbReconcileConnection (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  UINT8  Devctl;

  if (!Hc->HostStarted || ((Hc->PortStatus & (USB_PORT_STAT_CONNECTION | USB_PORT_STAT_RESET)) != 0)) {
    return;
  }

  Devctl = MusbRead8 (Hc, MUSB_DEVCTL);
  if ((Devctl & (MUSB_DEVCTL_FSDEV | MUSB_DEVCTL_LSDEV)) != 0) {
    Hc->PortStatus     |= USB_PORT_STAT_CONNECTION;
    Hc->PortChange     |= USB_PORT_STAT_C_CONNECTION;
    Hc->DeviceLowSpeed  = ((Devctl & MUSB_DEVCTL_LSDEV) != 0);
    DEBUG ((DEBUG_INFO, "MtkMusb: device present (devctl 0x%x), connection inferred from DEVCTL\n", (UINT32)Devctl));
  }
}

STATIC
BOOLEAN
MusbDeviceConnected (
  IN CONST MTKMUSB_HC_DEV  *Hc
  )
{
  return (Hc->PortStatus & USB_PORT_STAT_CONNECTION) != 0;
}

STATIC
VOID
MusbUpdatePortStatus (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  MusbHandleEvents (Hc);
  MusbReconcileConnection (Hc);
}

//
// ---------------------------------------------------------------------------
// Endpoint FIFO layout
// ---------------------------------------------------------------------------
//

//
// Vendor host-mode table: EP1..EP7 512/512, EP8 512/64, all single buffered;
// EP0 is the fixed 64-byte bidirectional FIFO at offset 0.  FIFOSZ holds
// log2(bytes) - 3, FIFOADD holds the byte offset divided by 8.
//
STATIC
VOID
MusbConfigureFifos (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  STATIC CONST UINT16  TxSize[MTKMUSB_EP_COUNT] = { 64, 512, 512, 512, 512, 512, 512, 512, 512 };
  STATIC CONST UINT16  RxSize[MTKMUSB_EP_COUNT] = { 64, 512, 512, 512, 512, 512, 512, 512, 64  };
  UINTN                Ep;
  UINTN                Offset;
  INTN                 HighBit;

  Offset = 0;
  for (Ep = 0; Ep < Hc->HwEpCount; Ep++) {
    Hc->EpTxMaxPacket[Ep] = TxSize[Ep];
    Hc->EpRxMaxPacket[Ep] = RxSize[Ep];

    MusbEpSelect (Hc, Ep);

    HighBit = HighBitSet32 ((UINT32)TxSize[Ep]);
    MusbWrite8 (Hc, MUSB_TXFIFOSZ, (UINT8)(HighBit - 3));
    MusbWrite16 (Hc, MUSB_TXFIFOADD, (UINT16)(Offset >> 3));

    HighBit = HighBitSet32 ((UINT32)RxSize[Ep]);
    MusbWrite8 (Hc, MUSB_RXFIFOSZ, (UINT8)(HighBit - 3));
    MusbWrite16 (Hc, MUSB_RXFIFOADD, (UINT16)(Offset >> 3));

    Offset += TxSize[Ep];
    if (Ep != 0) {
      Offset += RxSize[Ep];
    }
  }
}

//
// ---------------------------------------------------------------------------
// PHY (T-PHY v1, port 0)
// ---------------------------------------------------------------------------
//

STATIC
VOID
MtkMusbPhyRmw (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN UINTN                 Offset,
  IN UINT32                SetBits,
  IN UINT32                ClearBits
  )
{
  MmioWrite32 (Hc->PhyBase + Offset, (MmioRead32 (Hc->PhyBase + Offset) | SetBits) & ~ClearBits);
}

//
// Bring the USB2 PHY out of the state LK left it in and select the USB
// function: vendor usb_phy_poweron() plus the clear operations of
// phy-mtk-tphy.c u2_phy_instance_init().
//
STATIC
VOID
MtkMusbPhyInit (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  UINT32  Value;

  MtkMusbPhyRmw (Hc, MTKMUSB_U2PHYDTM0, 0, MTKMUSB_P2C_DTM0_INIT_CLEAR);
  MtkMusbPhyRmw (Hc, MTKMUSB_U2PHYDTM1, 0, MTKMUSB_P2C_RG_UART_EN);
  MtkMusbPhyRmw (Hc, MTKMUSB_U2PHYACR0, MTKMUSB_PA0_RG_USB20_INTR_EN, 0);
  MtkMusbPhyRmw (Hc, MTKMUSB_U2PHYACR4, 0, MTKMUSB_P2C_U2_GPIO_CTR_MSK);
  MtkMusbPhyRmw (Hc, MTKMUSB_U2PHYACR5, 0, MTKMUSB_PA5_RG_U2_HS_100U_U3_EN);

  Value = MmioRead32 (Hc->PhyBase + MTKMUSB_U2PHYACR6);
  Value &= ~(MTKMUSB_PA6_RG_U2_BC11_SW_EN | MTKMUSB_PA6_USB20_DP_100K_EN |
             MTKMUSB_PA6_RG_USB20_DM_100K_EN | MTKMUSB_PA6_RG_U2_SQTH);
  Value |= MTKMUSB_PA6_RG_USB20_DP_100K_MODE | MTKMUSB_PA6_SQTH_DEFAULT;
  MmioWrite32 (Hc->PhyBase + MTKMUSB_U2PHYACR6, Value);

  //
  // OTG enable: VBUS comparator on, session valid.  The MT6735 PHY has no
  // real VBUS sense; the controller sees the values forced here.
  //
  MtkMusbPhyRmw (Hc, MTKMUSB_U2PHYACR6, MTKMUSB_PA6_RG_U2_OTG_VBUSCMP_EN, 0);
  MtkMusbPhyRmw (Hc, MTKMUSB_U2PHYDTM1, MTKMUSB_P2C_RG_VBUSVALID | MTKMUSB_P2C_RG_AVALID, MTKMUSB_P2C_RG_SESSEND);

  gBS->Stall (800);
}

//
// Force the PHY into host mode with the two-step sequence every MediaTek
// driver uses: park it in "idle" (session ended) for 5 ms, then force
// VBUSVALID / AVALID / BVALID and IDDIG = 0 (A-side).  Bits 13..8 of
// U2PHYDTM1 are the force enables of bits 5..0.
//
STATIC
VOID
MtkMusbPhySetHost (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  UINT32  Dtm1;

  Dtm1 = MmioRead32 (Hc->PhyBase + MTKMUSB_U2PHYDTM1);
  Dtm1 &= ~(MTKMUSB_P2C_FORCE_MODE_MASK | MTKMUSB_P2C_RG_MODE_MASK);
  Dtm1 |= MTKMUSB_P2C_FORCE_MODE_MASK | MTKMUSB_P2C_IDLE_RG;
  MmioWrite32 (Hc->PhyBase + MTKMUSB_U2PHYDTM1, Dtm1);

  gBS->Stall (5 * 1000);

  Dtm1 = MmioRead32 (Hc->PhyBase + MTKMUSB_U2PHYDTM1);
  Dtm1 &= ~MTKMUSB_P2C_RG_MODE_MASK;
  Dtm1 |= MTKMUSB_P2C_HOST_RG;
  MmioWrite32 (Hc->PhyBase + MTKMUSB_U2PHYDTM1, Dtm1);
}

//
// ---------------------------------------------------------------------------
// Clock, DRVVBUS, VBUS
// ---------------------------------------------------------------------------
//

STATIC
VOID
MtkMusbEnableClock (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  UINT32  Gate;

  Gate = (UINT32)(1 << MTKMUSB_PERICFG_USB0_GATE_BIT);
  MmioWrite32 (Hc->PericfgBase + MTKMUSB_PERICFG_PDN0_CLR, Gate);

  if ((MmioRead32 (Hc->PericfgBase + MTKMUSB_PERICFG_PDN0_STA) & Gate) != 0) {
    DEBUG ((DEBUG_ERROR, "MtkMusb: PERI_USB0 clock gate did not open\n"));
  }
}

//
// Mux GPIO83 to the controller's DRVVBUS output.  MT6735 layout: 3 bits per
// pin, 10 pins per 0x10 register, plain read-modify-write (MtkMusbRegs.h).
//
STATIC
EFI_STATUS
MtkMusbMuxDrvvbus (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  UINT32  Value;
  UINT32  Shift;
  UINTN   Reg;

  if (Hc->PioBase == 0) {
    return EFI_NOT_FOUND;
  }

  Reg   = Hc->PioBase + MTKMUSB_DRVVBUS_MODE_REG_OFFSET;
  Shift = MTKMUSB_DRVVBUS_MODE_BIT;

  Value = MmioRead32 (Reg);
  Value &= ~(MTKMUSB_PIO_MODE_MASK << Shift);
  Value |= (UINT32)MTKMUSB_DRVVBUS_PIN_MODE << Shift;
  MmioWrite32 (Reg, Value);

  Value = MmioRead32 (Reg);
  if (((Value >> Shift) & MTKMUSB_PIO_MODE_MASK) != MTKMUSB_DRVVBUS_PIN_MODE) {
    DEBUG ((DEBUG_ERROR, "MtkMusb: GPIO83 mode readback %u\n", (UINT32)((Value >> Shift) & MTKMUSB_PIO_MODE_MASK)));
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

//
// Pad level of the ID pin (GPIO0), for diagnostics only.  Returns 2 when
// the pad is not a GPIO input.
//
STATIC
UINT32
MtkMusbReadIdPin (
  IN CONST MTKMUSB_HC_DEV  *Hc
  )
{
  UINT32  Mode;
  UINT32  Dir;

  if (Hc->PioBase == 0) {
    return 2;
  }

  Mode = (MmioRead32 (Hc->PioBase + MTKMUSB_PIO_MODE_REG_OFFSET (MTKMUSB_IDDIG_PIN)) >>
          MTKMUSB_PIO_MODE_BIT (MTKMUSB_IDDIG_PIN)) & MTKMUSB_PIO_MODE_MASK;
  Dir  = (MmioRead32 (Hc->PioBase + MTKMUSB_PIO_DIR_OFFSET + MTKMUSB_PIO_BANK_OFFSET (MTKMUSB_IDDIG_PIN)) >>
          MTKMUSB_PIO_BANK_BIT (MTKMUSB_IDDIG_PIN)) & 0x1;
  if ((Mode != 0) || (Dir != 0)) {
    return 2;
  }

  return (MmioRead32 (Hc->PioBase + MTKMUSB_IDDIG_DIN_REG_OFFSET) >> MTKMUSB_IDDIG_DIN_BIT) & 0x1;
}

//
// The 5 V for the port comes from the NCP1854 charger's OTG boost, which LK
// leaves switched off.  The I2C traffic lives in Ncp1854Lib.
//
STATIC
EFI_STATUS
MtkMusbVbusBoost (
  IN OUT MTKMUSB_HC_DEV  *Hc,
  IN BOOLEAN             Enable
  )
{
  EFI_STATUS  Status;

  Status = Ncp1854EnableOtg (Enable);
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "MtkMusb: NCP1854 OTG boost %a failed: %r (bus-powered devices will not come up)\n",
      Enable ? "on" : "off",
      Status
      ));
    return Status;
  }

  Hc->VbusBoostOn = Enable;
  return Status;
}

//
// ---------------------------------------------------------------------------
// Host session
// ---------------------------------------------------------------------------
//

//
// Core registers every host needs.  Mirrors musb_start() of the Linux
// MediaTek glue and the vendor musb_start().
//
STATIC
VOID
MusbStartCore (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  UINT8  Value;

  //
  // There is no GIC interrupt handler in UEFI: keep the controller's
  // interrupt from reaching the GIC while the core's own enables stay on,
  // so the status registers latch events exactly as they do under Linux.
  //
  MusbWrite32 (Hc, MTKMUSB_L1INTM, 0);

  MusbWrite8 (Hc, MUSB_TESTMODE, 0);
  MusbWrite8 (Hc, MUSB_POWER, MUSB_POWER_ISOUPDATE | MUSB_POWER_HSENAB);

  MusbWrite16 (Hc, MUSB_INTRTXE, Hc->EpMask);
  MusbWrite16 (Hc, MUSB_INTRRXE, (UINT16)(Hc->EpMask & ~BIT0));
  MusbWrite8 (Hc, MUSB_INTRUSBE, (UINT8)~MUSB_INTR_SOF);

  //
  // "Noise still SOF": keep the session and the SOFs when a babble is seen.
  //
  Value = MusbRead8 (Hc, MTKMUSB_BABBLE_CTL);
  Value = (UINT8)((Value | MTKMUSB_BABBLE_NOISE_STILL_SOF) & (UINT8)~MTKMUSB_BABBLE_CLR_EN);
  MusbWrite8 (Hc, MTKMUSB_BABBLE_CTL, Value);
}

STATIC
VOID
MusbStopCore (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  MusbWrite8 (Hc, MUSB_INTRUSBE, 0);
  MusbWrite16 (Hc, MUSB_INTRTXE, 0);
  MusbWrite16 (Hc, MUSB_INTRRXE, 0);
  MusbWrite8 (Hc, MUSB_INTRUSB, 0xFF);
  MusbWrite16 (Hc, MUSB_INTRTX, 0xFFFF);
  MusbWrite16 (Hc, MUSB_INTRRX, 0xFFFF);
  MusbWrite8 (Hc, MUSB_DEVCTL, 0);
  MusbWrite32 (Hc, MTKMUSB_L1INTM, 0);
  Hc->HostStarted = FALSE;
}

//
// Bring the controller from whatever state LK left it in (device mode for
// fastboot, or untouched) into a running host session.  The order follows
// the measured sequence of the V168 mainline mediatek.c
// (mtk_host_enable_work): drop SESSION -> PHY idle 5 ms -> PHY host ->
// set SESSION -> wait for VBUS valid -> core start -> SESSION again ->
// wait for DEVCTL.HM.
//
STATIC
EFI_STATUS
MusbStartHost (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  EFI_STATUS  Status;
  UINT8       Devctl;
  UINTN       Attempt;
  UINTN       Wait;

  Status = EFI_SUCCESS;

  MusbConfigureFifos (Hc);
  MusbStartCore (Hc);

  for (Attempt = 0; Attempt < MTKMUSB_HOST_ATTEMPTS; Attempt++) {
    //
    // Drop any session (a device session left by LK) before touching the PHY.
    //
    Devctl = MusbRead8 (Hc, MUSB_DEVCTL);
    MusbWrite8 (Hc, MUSB_DEVCTL, (UINT8)(Devctl & (UINT8)~MUSB_DEVCTL_SESSION));

    MtkMusbPhySetHost (Hc);

    Devctl = MusbRead8 (Hc, MUSB_DEVCTL);
    MusbWrite8 (Hc, MUSB_DEVCTL, (UINT8)(Devctl | MUSB_DEVCTL_SESSION));

    //
    // The PHY now forces VBUS valid; the controller samples it
    // asynchronously, so wait for DEVCTL.VBUS before going on.
    //
    for (Wait = 0; Wait < MTKMUSB_VBUS_VALID_TIMEOUT_US / MTKMUSB_POLL_US; Wait++) {
      Devctl = MusbRead8 (Hc, MUSB_DEVCTL);
      if ((Devctl & MUSB_DEVCTL_VBUS) == MUSB_DEVCTL_VBUS) {
        break;
      }

      gBS->Stall (MTKMUSB_POLL_US);
    }

    if (Attempt == 0) {
      DEBUG ((
        DEBUG_INFO,
        "MtkMusb: session on, devctl 0x%x after %u us of VBUS wait\n",
        (UINT32)Devctl,
        (UINT32)(Wait * MTKMUSB_POLL_US)
        ));
    }

    //
    // An A-device must keep SESSION set, or the core falls back to a B-device.
    //
    Devctl = MusbRead8 (Hc, MUSB_DEVCTL);
    if ((Devctl & MUSB_DEVCTL_SESSION) == 0) {
      MusbWrite8 (Hc, MUSB_DEVCTL, (UINT8)(Devctl | MUSB_DEVCTL_SESSION));
    }

    //
    // DEVCTL.HM is set by the core once it really runs as an A-device.
    //
    for (Wait = 0; Wait < MTKMUSB_HOST_LATCH_TIMEOUT_US / MTKMUSB_POLL_US; Wait++) {
      Devctl = MusbRead8 (Hc, MUSB_DEVCTL);
      if ((Devctl & MUSB_DEVCTL_HM) != 0) {
        break;
      }

      gBS->Stall (MTKMUSB_POLL_US);
    }

    if ((Devctl & MUSB_DEVCTL_HM) != 0) {
      break;
    }

    DEBUG ((DEBUG_WARN, "MtkMusb: host mode not latched (devctl 0x%x), attempt %u\n", (UINT32)Devctl, (UINT32)(Attempt + 1)));
    Status = EFI_TIMEOUT;
    gBS->Stall (10 * 1000);
  }

  if (EFI_ERROR (Status)) {
    Hc->HostStarted = FALSE;
    return Status;
  }

  Hc->HostStarted  = TRUE;
  Hc->PortStatus   = USB_PORT_STAT_POWER;
  Hc->PortChange   = 0;
  Hc->DeviceLowSpeed  = FALSE;
  Hc->DeviceHighSpeed = FALSE;

  //
  // Consume stale events, then pick up a device that is already attached.
  //
  MusbUpdatePortStatus (Hc);

  DEBUG ((
    DEBUG_INFO,
    "MtkMusb: host running, devctl 0x%x power 0x%x, port 0x%x/0x%x\n",
    (UINT32)MusbRead8 (Hc, MUSB_DEVCTL),
    (UINT32)MusbRead8 (Hc, MUSB_POWER),
    (UINT32)Hc->PortStatus,
    (UINT32)Hc->PortChange
    ));

  return EFI_SUCCESS;
}

//
// ---------------------------------------------------------------------------
// Bus control (function address, hub) and speed / interval encodings
// ---------------------------------------------------------------------------
//

STATIC
VOID
MusbSetAddress (
  IN OUT MTKMUSB_HC_DEV                          *Hc,
  IN UINTN                                       Ep,
  IN UINT8                                       DeviceAddress,
  IN CONST EFI_USB2_HC_TRANSACTION_TRANSLATOR    *Translator
  )
{
  UINT16  Hub;

  Hub = 0;
  if ((Translator != NULL) && (Translator->TranslatorHubAddress != 0)) {
    Hub = (UINT16)(Translator->TranslatorHubAddress | (Translator->TranslatorPortNumber << 8));
  }

  MusbWrite16 (Hc, MTKMUSB_TXFUNCADDR (Ep), DeviceAddress);
  MusbWrite16 (Hc, MTKMUSB_TXHUBADDR (Ep), Hub);
  MusbWrite16 (Hc, MTKMUSB_RXFUNCADDR (Ep), DeviceAddress);
  MusbWrite16 (Hc, MTKMUSB_RXHUBADDR (Ep), Hub);
}

STATIC
UINT8
MusbSpeedCode (
  IN UINT8  DeviceSpeed
  )
{
  switch (DeviceSpeed) {
    case EFI_USB_SPEED_LOW:
      return MUSB_SPEED_CODE_LOW;
    case EFI_USB_SPEED_FULL:
      return MUSB_SPEED_CODE_FULL;
    default:
      return MUSB_SPEED_CODE_HIGH;
  }
}

//
// RXINTERVAL / TXINTERVAL: bulk and control use 0 (no NAK limit); interrupt
// endpoints use frames for full/low speed and 2^n microframes for high
// speed.  UsbBusDxe hands the endpoint's bInterval down as PollingInterval
// (milliseconds for full-speed devices, the exponent for high-speed ones),
// so for a high-speed device a value of 16 or less is taken as the exponent.
//
STATIC
UINT8
MusbIntervalCode (
  IN UINT8   Type,
  IN UINT8   DeviceSpeed,
  IN UINTN   IntervalMs
  )
{
  UINTN  Units;
  UINT8  Code;

  if (Type != USB_ENDPOINT_INTERRUPT) {
    return 0;
  }

  if (IntervalMs == 0) {
    IntervalMs = 1;
  }

  if (DeviceSpeed != EFI_USB_SPEED_HIGH) {
    Code = (UINT8)((IntervalMs > 255) ? 255 : IntervalMs);
  } else if (IntervalMs <= 16) {
    Code = (UINT8)IntervalMs;
  } else {
    Units = IntervalMs * 8;
    Code  = 0;
    while ((Code < 16) && (((UINTN)1 << Code) < Units)) {
      Code++;
    }
  }

  return Code;
}

//
// ---------------------------------------------------------------------------
// Endpoint primitives (bulk / interrupt)
// ---------------------------------------------------------------------------
//

//
// Flush the transmit FIFO of a non-control endpoint (musb_h_tx_flush_fifo()):
// write FLUSHFIFO|TXPKTRDY while FIFONOTEMPTY is set, 1 ms between tries.
//
STATIC
BOOLEAN
MusbTxFlushFifo (
  IN OUT MTKMUSB_HC_DEV  *Hc,
  IN UINTN               Ep
  )
{
  UINT16  Csr;
  UINTN   Retries;

  Csr     = MusbEpRead16 (Hc, Ep, MUSB_TXCSR);
  Retries = MTKMUSB_TX_FLUSH_RETRIES;

  while ((Csr & MUSB_TXCSR_FIFONOTEMPTY) != 0) {
    if (Retries == 0) {
      DEBUG ((DEBUG_ERROR, "MtkMusb: TX%u fifo did not flush (csr 0x%x)\n", (UINT32)Ep, (UINT32)Csr));
      return FALSE;
    }

    Retries--;
    MusbEpWrite16 (Hc, Ep, MUSB_TXCSR, (UINT16)(MUSB_TXCSR_H_WZC_BITS | MUSB_TXCSR_FLUSHFIFO | MUSB_TXCSR_TXPKTRDY));
    Csr = MusbEpRead16 (Hc, Ep, MUSB_TXCSR);
    if ((Csr & MUSB_TXCSR_FIFONOTEMPTY) != 0) {
      gBS->Stall (1000);
    }
  }

  return TRUE;
}

//
// Scrub an RX endpoint: stop requesting, flush, clear every status bit.
// Written twice as the Linux driver does for double-buffered FIFOs.
// ExtraFlags is 0 or MUSB_RXCSR_CLRDATATOG.
//
STATIC
VOID
MusbRxFlushFifo (
  IN OUT MTKMUSB_HC_DEV  *Hc,
  IN UINTN               Ep,
  IN UINT16              ExtraFlags
  )
{
  UINT16  Value;

  Value = (UINT16)(ExtraFlags | MUSB_RXCSR_FLUSHFIFO | MUSB_RXCSR_RXPKTRDY);
  MusbEpWrite16 (Hc, Ep, MUSB_RXCSR, Value);
  MusbEpWrite16 (Hc, Ep, MUSB_RXCSR, Value);
}

STATIC
VOID
MusbTxAbort (
  IN OUT MTKMUSB_HC_DEV  *Hc,
  IN UINTN               Ep
  )
{
  UINT16  Csr;

  MusbTxFlushFifo (Hc, Ep);
  Csr = MusbEpRead16 (Hc, Ep, MUSB_TXCSR);
  Csr &= (UINT16)~(MUSB_TXCSR_AUTOSET | MUSB_TXCSR_DMAENAB | MUSB_TXCSR_H_RXSTALL |
                   MUSB_TXCSR_H_NAKTIMEOUT | MUSB_TXCSR_H_ERROR | MUSB_TXCSR_TXPKTRDY);
  MusbEpWrite16 (Hc, Ep, MUSB_TXCSR, Csr);
  MusbEpWrite16 (Hc, Ep, MUSB_TXCSR, Csr);
  MusbEpWrite8 (Hc, Ep, MUSB_TXINTERVAL, 0);
}

STATIC
VOID
MusbRxAbort (
  IN OUT MTKMUSB_HC_DEV  *Hc,
  IN UINTN               Ep
  )
{
  MusbRxFlushFifo (Hc, Ep, 0);
  MusbEpWrite8 (Hc, Ep, MUSB_RXINTERVAL, 0);
}

//
// Current data toggle of an endpoint, read back from the CSR (the toggle bit
// reads back while the "write enable" bit is clear).
//
STATIC
UINT8
MusbReadToggle (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN UINTN                 Ep,
  IN BOOLEAN               IsIn
  )
{
  UINT16  Csr;

  Csr = IsIn ? MusbEpRead16 (Hc, Ep, MUSB_RXCSR) : MusbEpRead16 (Hc, Ep, MUSB_TXCSR);
  if ((Csr & (IsIn ? MUSB_RXCSR_H_DATATOGGLE : MUSB_TXCSR_H_DATATOGGLE)) != 0) {
    return 1;
  }

  return 0;
}

//
// Program a transmit (host OUT) endpoint for a new transfer.
//
STATIC
VOID
MusbProgramTx (
  IN OUT MTKMUSB_HC_DEV                          *Hc,
  IN UINTN                                       Ep,
  IN UINT8                                       DeviceAddress,
  IN CONST EFI_USB2_HC_TRANSACTION_TRANSLATOR    *Translator,
  IN UINT8                                       TypeCode,
  IN UINTN                                       MaxPacket,
  IN UINT8                                       Interval,
  IN UINT8                                       Toggle
  )
{
  UINT16  Csr;

  MusbTxFlushFifo (Hc, Ep);

  Csr = MusbEpRead16 (Hc, Ep, MUSB_TXCSR);
  Csr &= (UINT16)~(MUSB_TXCSR_H_NAKTIMEOUT | MUSB_TXCSR_AUTOSET | MUSB_TXCSR_DMAENAB |
                   MUSB_TXCSR_FRCDATATOG | MUSB_TXCSR_DMAMODE | MUSB_TXCSR_CLRDATATOG |
                   MUSB_TXCSR_H_WR_DATATOGGLE | MUSB_TXCSR_H_DATATOGGLE | MUSB_TXCSR_H_RXSTALL |
                   MUSB_TXCSR_H_ERROR | MUSB_TXCSR_TXPKTRDY);
  Csr |= MUSB_TXCSR_MODE;
  if (Toggle != 0) {
    Csr |= (UINT16)(MUSB_TXCSR_H_WR_DATATOGGLE | MUSB_TXCSR_H_DATATOGGLE);
  } else {
    Csr |= MUSB_TXCSR_CLRDATATOG;
  }

  MusbEpWrite16 (Hc, Ep, MUSB_TXCSR, Csr);

  MusbSetAddress (Hc, Ep, DeviceAddress, Translator);
  MusbEpWrite16 (Hc, Ep, MUSB_TXMAXP, (UINT16)MaxPacket);
  MusbEpWrite8 (Hc, Ep, MUSB_TXTYPE, TypeCode);
  MusbEpWrite8 (Hc, Ep, MUSB_TXINTERVAL, Interval);
}

//
// Program a receive (host IN) endpoint and request the first packet.
//
STATIC
VOID
MusbProgramRx (
  IN OUT MTKMUSB_HC_DEV                          *Hc,
  IN UINTN                                       Ep,
  IN UINT8                                       DeviceAddress,
  IN CONST EFI_USB2_HC_TRANSACTION_TRANSLATOR    *Translator,
  IN UINT8                                       TypeCode,
  IN UINTN                                       MaxPacket,
  IN UINT8                                       Interval,
  IN UINT8                                       Toggle,
  IN BOOLEAN                                     NoYet
  )
{
  UINT16  Csr;

  MusbRxFlushFifo (Hc, Ep, MUSB_RXCSR_CLRDATATOG);

  MusbSetAddress (Hc, Ep, DeviceAddress, Translator);
  MusbEpWrite16 (Hc, Ep, MUSB_RXMAXP, (UINT16)MaxPacket);
  MusbEpWrite8 (Hc, Ep, MUSB_RXTYPE, TypeCode);
  MusbEpWrite8 (Hc, Ep, MUSB_RXINTERVAL, Interval);

  Csr = MUSB_RXCSR_H_REQPKT;
  if (Toggle != 0) {
    Csr |= (UINT16)(MUSB_RXCSR_H_WR_DATATOGGLE | MUSB_RXCSR_H_DATATOGGLE);
  }

  if (NoYet) {
    Csr |= MUSB_RXCSR_DISNYET;
  }

  MusbEpWrite16 (Hc, Ep, MUSB_RXCSR, Csr);
}

//
// Wait until the packet in the TX FIFO has been acknowledged.  A NAK timeout
// (only possible with a NAK limit programmed) is retried; stall and error
// are fatal.  *BudgetUs is the time left for the whole transfer.
//
STATIC
EFI_STATUS
MusbWaitTxPacket (
  IN OUT MTKMUSB_HC_DEV  *Hc,
  IN UINTN               Ep,
  IN OUT UINTN           *BudgetUs,
  OUT UINT32             *Result
  )
{
  UINT16  Csr;

  for ( ; ; ) {
    Csr = MusbEpRead16 (Hc, Ep, MUSB_TXCSR);

    if ((Csr & (MUSB_TXCSR_TXPKTRDY | MUSB_TXCSR_FIFONOTEMPTY)) == 0) {
      return EFI_SUCCESS;
    }

    if ((Csr & MUSB_TXCSR_H_RXSTALL) != 0) {
      *Result = EFI_USB_ERR_STALL;
      return EFI_DEVICE_ERROR;
    }

    if ((Csr & MUSB_TXCSR_H_ERROR) != 0) {
      *Result = EFI_USB_ERR_TIMEOUT;
      return EFI_DEVICE_ERROR;
    }

    if ((Csr & MUSB_TXCSR_H_NAKTIMEOUT) != 0) {
      MusbEpWrite16 (Hc, Ep, MUSB_TXCSR, (UINT16)(MUSB_TXCSR_H_WZC_BITS | MUSB_TXCSR_TXPKTRDY));
    }

    MusbHandleEvents (Hc);
    if (!MusbDeviceConnected (Hc)) {
      *Result = EFI_USB_ERR_SYSTEM;
      return EFI_DEVICE_ERROR;
    }

    if (*BudgetUs < MTKMUSB_POLL_US) {
      *Result = EFI_USB_ERR_TIMEOUT;
      return EFI_TIMEOUT;
    }

    *BudgetUs -= MTKMUSB_POLL_US;
    gBS->Stall (MTKMUSB_POLL_US);
  }
}

//
// Wait for a packet in the RX FIFO.  A NAK timeout stops the request (clear
// REQPKT first, then the timeout bit, as the programmer's guide requires)
// and is retried while time is left.
//
STATIC
EFI_STATUS
MusbWaitRxPacket (
  IN OUT MTKMUSB_HC_DEV  *Hc,
  IN UINTN               Ep,
  IN OUT UINTN           *BudgetUs,
  OUT UINT32             *Result
  )
{
  UINT16  Csr;

  for ( ; ; ) {
    Csr = MusbEpRead16 (Hc, Ep, MUSB_RXCSR);

    if ((Csr & MUSB_RXCSR_H_RXSTALL) != 0) {
      *Result = EFI_USB_ERR_STALL;
      return EFI_DEVICE_ERROR;
    }

    if ((Csr & MUSB_RXCSR_H_ERROR) != 0) {
      *Result = EFI_USB_ERR_TIMEOUT;
      return EFI_DEVICE_ERROR;
    }

    if ((Csr & MUSB_RXCSR_RXPKTRDY) != 0) {
      return EFI_SUCCESS;
    }

    if ((Csr & MUSB_RXCSR_DATAERROR) != 0) {
      MusbEpWrite16 (Hc, Ep, MUSB_RXCSR, (UINT16)(Csr & (UINT16)~MUSB_RXCSR_H_REQPKT));
      Csr = MusbEpRead16 (Hc, Ep, MUSB_RXCSR);
      MusbEpWrite16 (Hc, Ep, MUSB_RXCSR, (UINT16)((Csr | MUSB_RXCSR_H_WZC_BITS) & (UINT16)~MUSB_RXCSR_DATAERROR));
      Csr = MusbEpRead16 (Hc, Ep, MUSB_RXCSR);
      MusbEpWrite16 (Hc, Ep, MUSB_RXCSR, (UINT16)(Csr | MUSB_RXCSR_H_REQPKT));
    }

    MusbHandleEvents (Hc);
    if (!MusbDeviceConnected (Hc)) {
      *Result = EFI_USB_ERR_SYSTEM;
      return EFI_DEVICE_ERROR;
    }

    if (*BudgetUs < MTKMUSB_POLL_US) {
      *Result = EFI_USB_ERR_TIMEOUT;
      return EFI_TIMEOUT;
    }

    *BudgetUs -= MTKMUSB_POLL_US;
    gBS->Stall (MTKMUSB_POLL_US);
  }
}

//
// One bulk or interrupt transfer on one hardware endpoint.  *DataLength
// returns the number of bytes moved, *DataToggle the toggle for the next
// transfer.
//
STATIC
EFI_STATUS
MusbEpTransfer (
  IN OUT MTKMUSB_HC_DEV                          *Hc,
  IN UINTN                                       Ep,
  IN UINT8                                       DeviceAddress,
  IN UINT8                                       EndPointAddress,
  IN UINT8                                       DeviceSpeed,
  IN UINTN                                       MaxPacket,
  IN UINT8                                       Type,
  IN UINTN                                       IntervalMs,
  IN OUT UINT8                                   *DataToggle,
  IN OUT VOID                                    *Data,
  IN OUT UINTN                                   *DataLength,
  IN UINTN                                       TimeoutUs,
  IN CONST EFI_USB2_HC_TRANSACTION_TRANSLATOR    *Translator,
  OUT UINT32                                     *TransferResult
  )
{
  EFI_STATUS  Status;
  UINT8       TypeCode;
  UINT8       Interval;
  UINTN       BudgetUs;
  UINTN       Done;
  UINTN       Count;
  UINT16      Csr;
  BOOLEAN     IsIn;

  IsIn            = ((EndPointAddress & USB_ENDPOINT_DIR_IN) != 0);
  TypeCode        = (UINT8)(MusbSpeedCode (DeviceSpeed) | (Type << MUSB_TYPE_PROTO_SHIFT) | (EndPointAddress & MUSB_TYPE_REMOTE_END));
  Interval        = MusbIntervalCode (Type, DeviceSpeed, IntervalMs);
  BudgetUs        = TimeoutUs;
  Done            = 0;
  Status          = EFI_SUCCESS;
  *TransferResult = EFI_USB_NOERROR;

  if (IsIn) {
    MusbProgramRx (Hc, Ep, DeviceAddress, Translator, TypeCode, MaxPacket, Interval, *DataToggle, Type == USB_ENDPOINT_INTERRUPT);

    while (Done < *DataLength) {
      Status = MusbWaitRxPacket (Hc, Ep, &BudgetUs, TransferResult);
      if (EFI_ERROR (Status)) {
        break;
      }

      Count = MusbEpRead16 (Hc, Ep, MUSB_RXCOUNT);
      if (Count > *DataLength - Done) {
        //
        // Packet longer than the buffer: drain it and report overflow.
        //
        MusbFifoDiscard (Hc, Ep, Count);
        *TransferResult = EFI_USB_ERR_BUFFER;
        Status          = EFI_DEVICE_ERROR;
        break;
      }

      MusbFifoRead (Hc, Ep, (UINT8 *)Data + Done, Count);
      Done += Count;

      //
      // Acknowledge the packet; ask for the next one unless a short packet
      // or the buffer limit ends the transfer.
      //
      Csr = MusbEpRead16 (Hc, Ep, MUSB_RXCSR);
      Csr = (UINT16)((Csr | MUSB_RXCSR_H_WZC_BITS) & (UINT16)~(MUSB_RXCSR_RXPKTRDY | MUSB_RXCSR_H_REQPKT));
      if ((Done < *DataLength) && (Count == MaxPacket)) {
        Csr |= MUSB_RXCSR_H_REQPKT;
      }

      MusbEpWrite16 (Hc, Ep, MUSB_RXCSR, Csr);

      if (Count < MaxPacket) {
        break;
      }
    }

    if (EFI_ERROR (Status)) {
      MusbRxAbort (Hc, Ep);
    } else {
      *DataToggle = MusbReadToggle (Hc, Ep, TRUE);
    }
  } else {
    MusbProgramTx (Hc, Ep, DeviceAddress, Translator, TypeCode, MaxPacket, Interval, *DataToggle);

    while (Done < *DataLength) {
      Count = *DataLength - Done;
      if (Count > MaxPacket) {
        Count = MaxPacket;
      }

      MusbFifoWrite (Hc, Ep, (UINT8 *)Data + Done, Count);
      MusbEpWrite16 (Hc, Ep, MUSB_TXCSR, (UINT16)(MUSB_TXCSR_H_WZC_BITS | MUSB_TXCSR_TXPKTRDY));

      Status = MusbWaitTxPacket (Hc, Ep, &BudgetUs, TransferResult);
      if (EFI_ERROR (Status)) {
        break;
      }

      Done += Count;
    }

    if (EFI_ERROR (Status)) {
      MusbTxAbort (Hc, Ep);
    } else {
      *DataToggle = MusbReadToggle (Hc, Ep, FALSE);
    }
  }

  *DataLength = Done;
  return Status;
}

//
// ---------------------------------------------------------------------------
// Control transfers (EP0)
// ---------------------------------------------------------------------------
//

STATIC
VOID
MusbEp0Flush (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  UINT16  Csr;
  UINTN   Retries;

  Retries = 5;
  Csr     = MusbEpRead16 (Hc, 0, MUSB_CSR0);

  while (((Csr & (MUSB_CSR0_TXPKTRDY | MUSB_CSR0_RXPKTRDY)) != 0) && (Retries > 0)) {
    MusbEpWrite16 (Hc, 0, MUSB_CSR0, MUSB_CSR0_FLUSHFIFO);
    gBS->Stall (10);
    Retries--;
    Csr = MusbEpRead16 (Hc, 0, MUSB_CSR0);
  }

  MusbEpWrite16 (Hc, 0, MUSB_CSR0, 0);
}

//
// Wait for the CSR0 bits in Mask to reach the state WaitSet.  Returns
// EFI_TIMEOUT when the budget is used up and EFI_DEVICE_ERROR for stall,
// no response, NAK timeout or disconnect (*Result carries the detail).
//
STATIC
EFI_STATUS
MusbEp0Wait (
  IN OUT MTKMUSB_HC_DEV  *Hc,
  IN UINT16              Mask,
  IN BOOLEAN             WaitSet,
  IN OUT UINTN           *BudgetUs,
  OUT UINT32             *Result
  )
{
  UINT16  Csr;

  for ( ; ; ) {
    Csr = MusbEpRead16 (Hc, 0, MUSB_CSR0);
    if (WaitSet ? ((Csr & Mask) != 0) : ((Csr & Mask) == 0)) {
      return EFI_SUCCESS;
    }

    if ((Csr & MUSB_CSR0_H_RXSTALL) != 0) {
      *Result = EFI_USB_ERR_STALL;
      return EFI_DEVICE_ERROR;
    }

    if ((Csr & MUSB_CSR0_H_ERROR) != 0) {
      *Result = EFI_USB_ERR_TIMEOUT;
      return EFI_DEVICE_ERROR;
    }

    if ((Csr & MUSB_CSR0_H_NAKTIMEOUT) != 0) {
      *Result = EFI_USB_ERR_NAK;
      return EFI_DEVICE_ERROR;
    }

    MusbHandleEvents (Hc);
    if (!MusbDeviceConnected (Hc)) {
      *Result = EFI_USB_ERR_SYSTEM;
      return EFI_DEVICE_ERROR;
    }

    if (*BudgetUs < MTKMUSB_POLL_US) {
      *Result = EFI_USB_ERR_TIMEOUT;
      return EFI_TIMEOUT;
    }

    *BudgetUs -= MTKMUSB_POLL_US;
    gBS->Stall (MTKMUSB_POLL_US);
  }
}

//
// Abort sequence of musb_h_ep0_irq(): clear REQPKT first when a request is
// outstanding, flush otherwise, then reset the endpoint.
//
STATIC
VOID
MusbEp0Abort (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  UINT16  Csr;

  Csr = MusbEpRead16 (Hc, 0, MUSB_CSR0);
  if ((Csr & MUSB_CSR0_H_REQPKT) != 0) {
    MusbEpWrite16 (Hc, 0, MUSB_CSR0, (UINT16)(Csr & (UINT16)~MUSB_CSR0_H_REQPKT));
    MusbEpWrite16 (Hc, 0, MUSB_CSR0, (UINT16)(Csr & (UINT16)~(MUSB_CSR0_H_REQPKT | MUSB_CSR0_H_NAKTIMEOUT)));
  } else {
    MusbEp0Flush (Hc);
  }

  MusbEpWrite8 (Hc, 0, MUSB_NAKLIMIT0, 0);
  MusbEpWrite16 (Hc, 0, MUSB_CSR0, 0);
}

//
// One control transfer: SETUP, optional DATA stage, STATUS.  *DataLength
// returns the number of bytes moved.
//
STATIC
EFI_STATUS
MusbEp0Control (
  IN OUT MTKMUSB_HC_DEV                          *Hc,
  IN UINT8                                       DeviceAddress,
  IN UINT8                                       DeviceSpeed,
  IN UINTN                                       MaxPacket,
  IN CONST EFI_USB_DEVICE_REQUEST                *Request,
  IN EFI_USB_DATA_DIRECTION                      Direction,
  IN OUT VOID                                    *Data,
  IN OUT UINTN                                   *DataLength  OPTIONAL,
  IN UINTN                                       TimeoutUs,
  IN CONST EFI_USB2_HC_TRANSACTION_TRANSLATOR    *Translator,
  OUT UINT32                                     *TransferResult
  )
{
  EFI_STATUS  Status;
  UINTN       BudgetUs;
  UINTN       Done;
  UINTN       Count;
  UINT16      Csr;
  UINTN       Wanted;

  BudgetUs        = TimeoutUs;
  Done            = 0;
  Wanted          = (DataLength != NULL) ? *DataLength : 0;
  Status          = EFI_SUCCESS;
  *TransferResult = EFI_USB_NOERROR;

  MusbEp0Flush (Hc);
  MusbSetAddress (Hc, 0, DeviceAddress, Translator);
  MusbEpWrite8 (Hc, 0, MUSB_NAKLIMIT0, 0);
  MusbEpWrite8 (Hc, 0, MUSB_TYPE0, MusbSpeedCode (DeviceSpeed));

  //
  // SETUP stage
  //
  MusbFifoWrite (Hc, 0, Request, sizeof (EFI_USB_DEVICE_REQUEST));
  MusbEpWrite16 (Hc, 0, MUSB_CSR0, (UINT16)(MUSB_CSR0_H_SETUPPKT | MUSB_CSR0_TXPKTRDY));
  Status = MusbEp0Wait (Hc, MUSB_CSR0_TXPKTRDY, FALSE, &BudgetUs, TransferResult);
  if (EFI_ERROR (Status)) {
    goto Exit;
  }

  //
  // DATA stage
  //
  switch (Direction) {
    case EfiUsbDataIn:
      while (Done < Wanted) {
        MusbEpWrite16 (Hc, 0, MUSB_CSR0, MUSB_CSR0_H_REQPKT);
        Status = MusbEp0Wait (Hc, MUSB_CSR0_RXPKTRDY, TRUE, &BudgetUs, TransferResult);
        if (EFI_ERROR (Status)) {
          goto Exit;
        }

        Count = MusbEpRead16 (Hc, 0, MUSB_COUNT0) & 0xFF;
        if (Count > Wanted - Done) {
          MusbFifoDiscard (Hc, 0, Count);
          *TransferResult = EFI_USB_ERR_BUFFER;
          Status          = EFI_DEVICE_ERROR;
          goto Exit;
        }

        MusbFifoRead (Hc, 0, (UINT8 *)Data + Done, Count);
        Done += Count;

        Csr = (UINT16)((MusbEpRead16 (Hc, 0, MUSB_CSR0) | MUSB_CSR0_H_WZC_BITS) & (UINT16)~(MUSB_CSR0_RXPKTRDY | MUSB_CSR0_H_REQPKT));
        MusbEpWrite16 (Hc, 0, MUSB_CSR0, Csr);

        if (Count < MaxPacket) {
          break;      // short packet ends the stage
        }
      }

      break;

    case EfiUsbDataOut:
      while (Done < Wanted) {
        Count = Wanted - Done;
        if (Count > MaxPacket) {
          Count = MaxPacket;
        }

        MusbFifoWrite (Hc, 0, (UINT8 *)Data + Done, Count);
        MusbEpWrite16 (Hc, 0, MUSB_CSR0, MUSB_CSR0_TXPKTRDY);
        Status = MusbEp0Wait (Hc, MUSB_CSR0_TXPKTRDY, FALSE, &BudgetUs, TransferResult);
        if (EFI_ERROR (Status)) {
          goto Exit;
        }

        Done += Count;
      }

      break;

    default:
      //
      // EfiUsbNoData: no DATA stage.
      //
      break;
  }

  //
  // STATUS stage runs opposite to the DATA stage; PING is disabled as in
  // the Linux driver.
  //
  if ((Direction == EfiUsbDataIn) && (Wanted != 0)) {
    MusbEpWrite16 (Hc, 0, MUSB_CSR0, (UINT16)(MUSB_CSR0_H_STATUSPKT | MUSB_CSR0_TXPKTRDY | MUSB_CSR0_H_DIS_PING));
    Status = MusbEp0Wait (Hc, MUSB_CSR0_TXPKTRDY, FALSE, &BudgetUs, TransferResult);
  } else {
    MusbEpWrite16 (Hc, 0, MUSB_CSR0, (UINT16)(MUSB_CSR0_H_STATUSPKT | MUSB_CSR0_H_REQPKT | MUSB_CSR0_H_DIS_PING));
    Status = MusbEp0Wait (Hc, MUSB_CSR0_RXPKTRDY, TRUE, &BudgetUs, TransferResult);
    if (!EFI_ERROR (Status)) {
      Csr = (UINT16)((MusbEpRead16 (Hc, 0, MUSB_CSR0) | MUSB_CSR0_H_WZC_BITS) & (UINT16)~(MUSB_CSR0_RXPKTRDY | MUSB_CSR0_H_REQPKT));
      MusbEpWrite16 (Hc, 0, MUSB_CSR0, Csr);
    }
  }

Exit:
  if (EFI_ERROR (Status)) {
    MusbEp0Abort (Hc);
  }

  if (DataLength != NULL) {
    *DataLength = Done;
  }

  return Status;
}

//
// ---------------------------------------------------------------------------
// Asynchronous interrupt transfers
// ---------------------------------------------------------------------------
//

STATIC
VOID
MusbUpdatePollTimer (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  EFI_STATUS  Status;

  if (!IsListEmpty (&Hc->AsyncList)) {
    Status = gBS->SetTimer (Hc->PollTimer, TimerPeriodic, EFI_TIMER_PERIOD_MILLISECONDS (MTKMUSB_ASYNC_POLL_INTERVAL_MS));
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "MtkMusb: poll timer start failed: %r\n", Status));
    }
  } else {
    gBS->SetTimer (Hc->PollTimer, TimerCancel, 0);
  }
}

STATIC
VOID
MusbFreeAsync (
  IN OUT MTKMUSB_ASYNC_INT  *Async,
  IN OUT MTKMUSB_HC_DEV     *Hc
  )
{
  if (Async->HwEp != 0) {
    if (Async->IsIn) {
      MusbRxAbort (Hc, Async->HwEp);
    } else {
      MusbTxAbort (Hc, Async->HwEp);
    }

    Hc->AsyncEpInUse &= (UINT16)~(1 << Async->HwEp);
  }

  if (Async->Data != NULL) {
    FreePool (Async->Data);
  }

  RemoveEntryList (&Async->Link);
  FreePool (Async);
}

STATIC
MTKMUSB_ASYNC_INT *
MusbFindAsync (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN UINT8                 DeviceAddress,
  IN UINT8                 EndPointAddress
  )
{
  LIST_ENTRY         *Node;
  MTKMUSB_ASYNC_INT  *Async;

  BASE_LIST_FOR_EACH (Node, &Hc->AsyncList) {
    Async = MTKMUSB_ASYNC_FROM_NODE (Node);
    if ((Async->DeviceAddress == DeviceAddress) && (Async->EndPointAddress == EndPointAddress)) {
      return Async;
    }
  }

  return NULL;
}

//
// Lowest free hardware endpoint for an asynchronous pipe; EP0 is control and
// EP1 is kept for synchronous bulk traffic.
//
STATIC
UINTN
MusbAllocAsyncEp (
  IN CONST MTKMUSB_HC_DEV  *Hc,
  IN BOOLEAN               IsIn,
  IN UINTN                 MaxPacket
  )
{
  UINTN  Ep;

  for (Ep = MTKMUSB_BULK_EP + 1; Ep < Hc->HwEpCount; Ep++) {
    if ((Hc->AsyncEpInUse & (1 << Ep)) != 0) {
      continue;
    }

    if (IsIn && (MaxPacket > Hc->EpRxMaxPacket[Ep])) {
      continue;
    }

    if (!IsIn && (MaxPacket > Hc->EpTxMaxPacket[Ep])) {
      continue;
    }

    return Ep;
  }

  return 0;
}

//
// Poll all asynchronous interrupt transfers.  Runs at TPL_NOTIFY every
// MTKMUSB_ASYNC_POLL_INTERVAL_MS.  A received report is handed to the
// callback and the pipe re-armed; an error is reported once and the pipe
// left alone until the class driver cancels and re-submits it.
//
STATIC
VOID
EFIAPI
MusbAsyncPoll (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  MTKMUSB_HC_DEV     *Hc;
  LIST_ENTRY         *Node;
  LIST_ENTRY         *Next;
  MTKMUSB_ASYNC_INT  *Async;
  BOOLEAN            Complete;
  UINT32             Result;
  UINTN              Report;
  UINTN              Count;
  UINT16             Csr;
  EFI_TPL            OldTpl;

  (VOID)Event;

  Hc     = (MTKMUSB_HC_DEV *)Context;
  OldTpl = gBS->RaiseTPL (MTKMUSB_TPL);

  MusbHandleEvents (Hc);

  BASE_LIST_FOR_EACH_SAFE (Node, Next, &Hc->AsyncList) {
    Async = MTKMUSB_ASYNC_FROM_NODE (Node);
    if (Async->Faulted) {
      continue;
    }

    Complete = FALSE;
    Result   = EFI_USB_NOERROR;
    Report   = 0;

    if (!MusbDeviceConnected (Hc)) {
      Result   = EFI_USB_ERR_SYSTEM;
      Complete = TRUE;
    } else if (Async->IsIn) {
      Csr = MusbEpRead16 (Hc, Async->HwEp, MUSB_RXCSR);
      if ((Csr & MUSB_RXCSR_RXPKTRDY) != 0) {
        Count = MusbEpRead16 (Hc, Async->HwEp, MUSB_RXCOUNT);
        if (Count > Async->Capacity) {
          MusbFifoDiscard (Hc, Async->HwEp, Count);
          Result   = EFI_USB_ERR_BUFFER;
          Complete = TRUE;
        } else {
          MusbFifoRead (Hc, Async->HwEp, Async->Data, Count);
          Report   = Count;
          Complete = TRUE;
        }

        Csr = (UINT16)((Csr | MUSB_RXCSR_H_WZC_BITS) & (UINT16)~(MUSB_RXCSR_RXPKTRDY | MUSB_RXCSR_H_REQPKT));
        MusbEpWrite16 (Hc, Async->HwEp, MUSB_RXCSR, Csr);
      } else if ((Csr & MUSB_RXCSR_H_RXSTALL) != 0) {
        Result   = EFI_USB_ERR_STALL;
        Complete = TRUE;
      } else if ((Csr & MUSB_RXCSR_H_ERROR) != 0) {
        Result   = EFI_USB_ERR_TIMEOUT;
        Complete = TRUE;
      } else if ((Csr & MUSB_RXCSR_DATAERROR) != 0) {
        MusbRxFlushFifo (Hc, Async->HwEp, 0);
        MusbEpWrite16 (Hc, Async->HwEp, MUSB_RXCSR, MUSB_RXCSR_H_REQPKT);
      }
    } else {
      //
      // Asynchronous interrupt OUT: send the buffer on every poll.
      //
      MusbFifoWrite (Hc, Async->HwEp, Async->Data, Async->Capacity);
      MusbEpWrite16 (Hc, Async->HwEp, MUSB_TXCSR, (UINT16)(MUSB_TXCSR_H_WZC_BITS | MUSB_TXCSR_TXPKTRDY));
      Report   = Async->Capacity;
      Complete = TRUE;
    }

    if (!Complete) {
      continue;
    }

    if (Result != EFI_USB_NOERROR) {
      Async->Faulted = TRUE;
      if (Async->IsIn) {
        MusbRxAbort (Hc, Async->HwEp);
      }
    } else if (Async->IsIn) {
      Csr = (UINT16)(MusbEpRead16 (Hc, Async->HwEp, MUSB_RXCSR) | MUSB_RXCSR_H_REQPKT);
      MusbEpWrite16 (Hc, Async->HwEp, MUSB_RXCSR, Csr);
    }

    if (Async->Callback != NULL) {
      //
      // The callback may call back into this driver (cancel / re-submit);
      // lower the TPL as EhciDxe does and do not touch Async afterwards.
      //
      gBS->RestoreTPL (OldTpl);
      Async->Callback (Async->Data, Report, Async->Context, Result);
      OldTpl = gBS->RaiseTPL (MTKMUSB_TPL);
    }
  }

  gBS->RestoreTPL (OldTpl);
}

//
// Protocol member: asynchronous interrupt transfer.  Because
// EFI_USB2_HC_PROTOCOL carries no buffer pointer for asynchronous pipes,
// the driver owns the buffer and passes it to the callback (EHCI does the
// same with a copy).
//
STATIC
EFI_STATUS
EFIAPI
MusbAsyncInterruptTransfer (
  IN     EFI_USB2_HC_PROTOCOL                                *This,
  IN     UINT8                                               DeviceAddress,
  IN     UINT8                                               EndPointAddress,
  IN     UINT8                                               DeviceSpeed,
  IN     UINTN                                               MaximumPacketLength,
  IN     BOOLEAN                                             IsNewTransfer,
  IN OUT UINT8                                               *DataToggle,
  IN     UINTN                                               PollingInterval  OPTIONAL,
  IN     UINTN                                               DataLength       OPTIONAL,
  IN     EFI_USB2_HC_TRANSACTION_TRANSLATOR                  *Translator      OPTIONAL,
  IN     EFI_ASYNC_USB_TRANSFER_CALLBACK                     CallBackFunction OPTIONAL,
  IN     VOID                                                *Context         OPTIONAL
  )
{
  MTKMUSB_HC_DEV     *Hc;
  MTKMUSB_ASYNC_INT  *Async;
  EFI_TPL            OldTpl;
  EFI_STATUS         Status;
  UINT8              TypeCode;

  if (DataToggle == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Hc     = MTKMUSB_HC_FROM_THIS (This);
  Status = EFI_SUCCESS;

  OldTpl = gBS->RaiseTPL (MTKMUSB_TPL);

  if (!IsNewTransfer) {
    Async = MusbFindAsync (Hc, DeviceAddress, EndPointAddress);
    if (Async == NULL) {
      Status = EFI_NOT_FOUND;
    } else {
      if (Async->HwEp != 0) {
        *DataToggle = MusbReadToggle (Hc, Async->HwEp, Async->IsIn);
      }

      MusbFreeAsync (Async, Hc);
      MusbUpdatePollTimer (Hc);
    }

    goto Exit;
  }

  if ((DataLength == 0) || (*DataToggle > 1) || ((EndPointAddress & MUSB_TYPE_REMOTE_END) == 0) ||
      (MaximumPacketLength == 0) || (MaximumPacketLength > MTKMUSB_FIFO_PACKET_MAX) ||
      (DeviceSpeed == EFI_USB_SPEED_SUPER)) {
    Status = EFI_INVALID_PARAMETER;
    goto Exit;
  }

  if (MusbFindAsync (Hc, DeviceAddress, EndPointAddress) != NULL) {
    Status = EFI_INVALID_PARAMETER;
    goto Exit;
  }

  if (((EndPointAddress & USB_ENDPOINT_DIR_IN) == 0) && (DataLength > MaximumPacketLength)) {
    //
    // An asynchronous OUT pipe sends one packet per poll.
    //
    Status = EFI_INVALID_PARAMETER;
    goto Exit;
  }

  Async = AllocateZeroPool (sizeof (*Async));
  if (Async == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
    goto Exit;
  }

  Async->Signature       = MTKMUSB_ASYNC_SIGNATURE;
  Async->DeviceAddress   = DeviceAddress;
  Async->EndPointAddress = EndPointAddress;
  Async->DeviceSpeed     = DeviceSpeed;
  Async->MaxPacket       = MaximumPacketLength;
  Async->Capacity        = DataLength;
  Async->PollingInterval = PollingInterval;
  Async->IsIn            = ((EndPointAddress & USB_ENDPOINT_DIR_IN) != 0);
  Async->Callback        = CallBackFunction;
  Async->Context         = Context;
  if (Translator != NULL) {
    Async->Translator = *Translator;
  }

  Async->HwEp = (UINT8)MusbAllocAsyncEp (Hc, Async->IsIn, MaximumPacketLength);
  if (Async->HwEp == 0) {
    Status = EFI_OUT_OF_RESOURCES;
    goto FreeAsync;
  }

  Async->Data = AllocateZeroPool (DataLength);
  if (Async->Data == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
    goto FreeAsync;
  }

  Hc->AsyncEpInUse |= (UINT16)(1 << Async->HwEp);
  TypeCode = (UINT8)(MusbSpeedCode (DeviceSpeed) | (USB_ENDPOINT_INTERRUPT << MUSB_TYPE_PROTO_SHIFT) | (EndPointAddress & MUSB_TYPE_REMOTE_END));

  if (Async->IsIn) {
    MusbProgramRx (
      Hc,
      Async->HwEp,
      DeviceAddress,
      (Translator != NULL) ? &Async->Translator : NULL,
      TypeCode,
      MaximumPacketLength,
      MusbIntervalCode (USB_ENDPOINT_INTERRUPT, DeviceSpeed, PollingInterval),
      *DataToggle,
      TRUE
      );
  } else {
    MusbProgramTx (
      Hc,
      Async->HwEp,
      DeviceAddress,
      (Translator != NULL) ? &Async->Translator : NULL,
      TypeCode,
      MaximumPacketLength,
      MusbIntervalCode (USB_ENDPOINT_INTERRUPT, DeviceSpeed, PollingInterval),
      *DataToggle
      );
  }

  InsertTailList (&Hc->AsyncList, &Async->Link);
  MusbUpdatePollTimer (Hc);
  goto Exit;

FreeAsync:
  FreePool (Async);

Exit:
  gBS->RestoreTPL (OldTpl);
  return Status;
}

STATIC
VOID
MusbCancelAllAsync (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  MTKMUSB_ASYNC_INT  *Async;

  while (!IsListEmpty (&Hc->AsyncList)) {
    Async = MTKMUSB_ASYNC_FROM_NODE (GetFirstNode (&Hc->AsyncList));
    MusbFreeAsync (Async, Hc);
  }
}

//
// ---------------------------------------------------------------------------
// EFI_USB2_HC_PROTOCOL: controller management
// ---------------------------------------------------------------------------
//

/**
  GetCapability: high-speed controller with one root port, no 64-bit DMA.
**/
STATIC
EFI_STATUS
EFIAPI
MusbGetCapability (
  IN  EFI_USB2_HC_PROTOCOL  *This,
  OUT UINT8                 *MaxSpeed,
  OUT UINT8                 *PortNumber,
  OUT UINT8                 *Is64BitCapable
  )
{
  (VOID)This;

  if ((MaxSpeed == NULL) || (PortNumber == NULL) || (Is64BitCapable == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  *MaxSpeed       = EFI_USB_SPEED_HIGH;
  *PortNumber     = 1;
  *Is64BitCapable = FALSE;

  return EFI_SUCCESS;
}

/**
  Reset: re-initialise the controller and restart the host session.
**/
STATIC
EFI_STATUS
EFIAPI
MusbReset (
  IN EFI_USB2_HC_PROTOCOL  *This,
  IN UINT16                Attributes
  )
{
  MTKMUSB_HC_DEV  *Hc;
  EFI_TPL         OldTpl;
  EFI_STATUS      Status;

  Hc = MTKMUSB_HC_FROM_THIS (This);

  switch (Attributes) {
    case EFI_USB_HC_RESET_GLOBAL:
    case EFI_USB_HC_RESET_HOST_CONTROLLER:
      break;

    case EFI_USB_HC_RESET_GLOBAL_WITH_DEBUG:
    case EFI_USB_HC_RESET_HOST_WITH_DEBUG:
      return EFI_UNSUPPORTED;

    default:
      return EFI_INVALID_PARAMETER;
  }

  OldTpl = gBS->RaiseTPL (MTKMUSB_TPL);

  MusbCancelAllAsync (Hc);
  MusbUpdatePollTimer (Hc);
  MusbStopCore (Hc);

  Status = MusbStartHost (Hc);

  gBS->RestoreTPL (OldTpl);
  return Status;
}

/**
  GetState: operational while the host session runs, halted otherwise.
  Suspend is never reported (no automatic suspend in this driver).
**/
STATIC
EFI_STATUS
EFIAPI
MusbGetState (
  IN   EFI_USB2_HC_PROTOCOL  *This,
  OUT  EFI_USB_HC_STATE      *State
  )
{
  MTKMUSB_HC_DEV  *Hc;

  if (State == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Hc = MTKMUSB_HC_FROM_THIS (This);

  *State = Hc->HostStarted ? EfiUsbHcStateOperational : EfiUsbHcStateHalt;
  return EFI_SUCCESS;
}

/**
  SetState: start (operational) or stop (halt) the host session.
**/
STATIC
EFI_STATUS
EFIAPI
MusbSetState (
  IN EFI_USB2_HC_PROTOCOL  *This,
  IN EFI_USB_HC_STATE      State
  )
{
  MTKMUSB_HC_DEV  *Hc;
  EFI_TPL         OldTpl;
  EFI_STATUS      Status;
  UINT8           Devctl;

  Hc = MTKMUSB_HC_FROM_THIS (This);

  switch (State) {
    case EfiUsbHcStateHalt:
    case EfiUsbHcStateOperational:
      break;

    case EfiUsbHcStateSuspend:
      return EFI_UNSUPPORTED;

    default:
      return EFI_INVALID_PARAMETER;
  }

  Status = EFI_SUCCESS;
  OldTpl = gBS->RaiseTPL (MTKMUSB_TPL);

  if (State == EfiUsbHcStateHalt) {
    MusbCancelAllAsync (Hc);
    MusbUpdatePollTimer (Hc);
    Devctl = MusbRead8 (Hc, MUSB_DEVCTL);
    MusbWrite8 (Hc, MUSB_DEVCTL, (UINT8)(Devctl & (UINT8)~MUSB_DEVCTL_SESSION));
    Hc->HostStarted = FALSE;
    Hc->PortStatus  = 0;
    Hc->PortChange  = 0;
  } else if (!Hc->HostStarted) {
    Status = MusbStartHost (Hc);
  }

  gBS->RestoreTPL (OldTpl);
  return Status;
}

//
// ---------------------------------------------------------------------------
// EFI_USB2_HC_PROTOCOL: transfers
// ---------------------------------------------------------------------------
//

/**
  ControlTransfer: SETUP / DATA / STATUS on EP0.
**/
STATIC
EFI_STATUS
EFIAPI
MusbControlTransfer (
  IN     EFI_USB2_HC_PROTOCOL                *This,
  IN     UINT8                               DeviceAddress,
  IN     UINT8                               DeviceSpeed,
  IN     UINTN                               MaximumPacketLength,
  IN     EFI_USB_DEVICE_REQUEST              *Request,
  IN     EFI_USB_DATA_DIRECTION              TransferDirection,
  IN OUT VOID                                *Data       OPTIONAL,
  IN OUT UINTN                               *DataLength OPTIONAL,
  IN     UINTN                               TimeOut,
  IN     EFI_USB2_HC_TRANSACTION_TRANSLATOR  *Translator,
  OUT    UINT32                              *TransferResult
  )
{
  MTKMUSB_HC_DEV  *Hc;
  EFI_TPL         OldTpl;
  EFI_STATUS      Status;
  UINTN           TimeoutUs;

  if ((Request == NULL) || (TransferResult == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((TransferDirection != EfiUsbDataIn) && (TransferDirection != EfiUsbDataOut) && (TransferDirection != EfiUsbNoData)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((TransferDirection == EfiUsbNoData) && ((Data != NULL) || ((DataLength != NULL) && (*DataLength != 0)))) {
    return EFI_INVALID_PARAMETER;
  }

  if ((TransferDirection != EfiUsbNoData) && ((Data == NULL) || (DataLength == NULL) || (*DataLength == 0))) {
    return EFI_INVALID_PARAMETER;
  }

  if ((MaximumPacketLength != 8) && (MaximumPacketLength != 16) &&
      (MaximumPacketLength != 32) && (MaximumPacketLength != 64)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((DeviceSpeed == EFI_USB_SPEED_LOW) && (MaximumPacketLength != 8)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((DeviceSpeed != EFI_USB_SPEED_LOW) && (DeviceSpeed != EFI_USB_SPEED_FULL) && (DeviceSpeed != EFI_USB_SPEED_HIGH)) {
    return EFI_INVALID_PARAMETER;
  }

  TimeoutUs = (TimeOut == 0) ? MTKMUSB_DEFAULT_TIMEOUT_US : TimeOut * 1000;

  Hc              = MTKMUSB_HC_FROM_THIS (This);
  *TransferResult = EFI_USB_ERR_SYSTEM;

  OldTpl = gBS->RaiseTPL (MTKMUSB_TPL);

  MusbUpdatePortStatus (Hc);
  if (!Hc->HostStarted) {
    Status = EFI_DEVICE_ERROR;
  } else if (!MusbDeviceConnected (Hc)) {
    *TransferResult = EFI_USB_ERR_NOTEXECUTE;
    Status          = EFI_DEVICE_ERROR;
  } else {
    Status = MusbEp0Control (
               Hc,
               DeviceAddress,
               DeviceSpeed,
               MaximumPacketLength,
               Request,
               TransferDirection,
               Data,
               DataLength,
               TimeoutUs,
               Translator,
               TransferResult
               );
  }

  gBS->RestoreTPL (OldTpl);

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_VERBOSE, "MtkMusb: control transfer error %r, result 0x%x\n", Status, *TransferResult));
  }

  return Status;
}

/**
  BulkTransfer on EP1.  Only Data[0] is used, as in EhciDxe.
**/
STATIC
EFI_STATUS
EFIAPI
MusbBulkTransfer (
  IN     EFI_USB2_HC_PROTOCOL                *This,
  IN     UINT8                               DeviceAddress,
  IN     UINT8                               EndPointAddress,
  IN     UINT8                               DeviceSpeed,
  IN     UINTN                               MaximumPacketLength,
  IN     UINT8                               DataBuffersNumber,
  IN OUT VOID                                *Data[EFI_USB_MAX_BULK_BUFFER_NUM],
  IN OUT UINTN                               *DataLength,
  IN OUT UINT8                               *DataToggle,
  IN     UINTN                               TimeOut,
  IN     EFI_USB2_HC_TRANSACTION_TRANSLATOR  *Translator,
  OUT    UINT32                              *TransferResult
  )
{
  MTKMUSB_HC_DEV  *Hc;
  EFI_TPL         OldTpl;
  EFI_STATUS      Status;
  UINTN           TimeoutUs;

  if ((DataLength == NULL) || (*DataLength == 0) || (Data == NULL) || (Data[0] == NULL) || (TransferResult == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((DataToggle == NULL) || (*DataToggle > 1)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((DataBuffersNumber == 0) || (DataBuffersNumber > EFI_USB_MAX_BULK_BUFFER_NUM)) {
    return EFI_INVALID_PARAMETER;
  }

  if (((EndPointAddress & MUSB_TYPE_REMOTE_END) == 0) || (MaximumPacketLength == 0) ||
      (MaximumPacketLength > MTKMUSB_FIFO_PACKET_MAX)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((DeviceSpeed == EFI_USB_SPEED_LOW) || (DeviceSpeed == EFI_USB_SPEED_SUPER) ||
      ((DeviceSpeed == EFI_USB_SPEED_FULL) && (MaximumPacketLength > 64)) ||
      ((DeviceSpeed == EFI_USB_SPEED_HIGH) && (MaximumPacketLength > 512))) {
    return EFI_INVALID_PARAMETER;
  }

  TimeoutUs = (TimeOut == 0) ? MTKMUSB_DEFAULT_TIMEOUT_US : TimeOut * 1000;

  Hc              = MTKMUSB_HC_FROM_THIS (This);
  *TransferResult = EFI_USB_ERR_SYSTEM;

  OldTpl = gBS->RaiseTPL (MTKMUSB_TPL);

  MusbUpdatePortStatus (Hc);
  if (!Hc->HostStarted) {
    Status = EFI_DEVICE_ERROR;
  } else if (!MusbDeviceConnected (Hc)) {
    *TransferResult = EFI_USB_ERR_NOTEXECUTE;
    Status          = EFI_DEVICE_ERROR;
  } else {
    Status = MusbEpTransfer (
               Hc,
               MTKMUSB_BULK_EP,
               DeviceAddress,
               EndPointAddress,
               DeviceSpeed,
               MaximumPacketLength,
               USB_ENDPOINT_BULK,
               0,
               DataToggle,
               Data[0],
               DataLength,
               TimeoutUs,
               Translator,
               TransferResult
               );
  }

  gBS->RestoreTPL (OldTpl);

  if (EFI_ERROR (Status)) {
    DEBUG ((
      (Status == EFI_TIMEOUT) ? DEBUG_VERBOSE : DEBUG_ERROR,
      "MtkMusb: bulk transfer error %r, result 0x%x\n",
      Status,
      *TransferResult
      ));
  }

  return Status;
}

/**
  SyncInterruptTransfer on EP1 (synchronous transfers never overlap with
  bulk transfers or the asynchronous poll).
**/
STATIC
EFI_STATUS
EFIAPI
MusbSyncInterruptTransfer (
  IN     EFI_USB2_HC_PROTOCOL                *This,
  IN     UINT8                               DeviceAddress,
  IN     UINT8                               EndPointAddress,
  IN     UINT8                               DeviceSpeed,
  IN     UINTN                               MaximumPacketLength,
  IN OUT VOID                                *Data,
  IN OUT UINTN                               *DataLength,
  IN OUT UINT8                               *DataToggle,
  IN     UINTN                               TimeOut,
  IN     EFI_USB2_HC_TRANSACTION_TRANSLATOR  *Translator,
  OUT    UINT32                              *TransferResult
  )
{
  MTKMUSB_HC_DEV  *Hc;
  EFI_TPL         OldTpl;
  EFI_STATUS      Status;
  UINTN           TimeoutUs;

  if ((DataLength == NULL) || (*DataLength == 0) || (Data == NULL) || (TransferResult == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((DataToggle == NULL) || (*DataToggle > 1)) {
    return EFI_INVALID_PARAMETER;
  }

  if (((EndPointAddress & MUSB_TYPE_REMOTE_END) == 0) || (MaximumPacketLength == 0) ||
      (MaximumPacketLength > MTKMUSB_FIFO_PACKET_MAX)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((DeviceSpeed == EFI_USB_SPEED_SUPER) ||
      ((DeviceSpeed == EFI_USB_SPEED_FULL) && (MaximumPacketLength > 1023)) ||
      ((DeviceSpeed == EFI_USB_SPEED_HIGH) && (MaximumPacketLength > 1024))) {
    return EFI_INVALID_PARAMETER;
  }

  TimeoutUs = (TimeOut == 0) ? MTKMUSB_DEFAULT_TIMEOUT_US : TimeOut * 1000;

  Hc              = MTKMUSB_HC_FROM_THIS (This);
  *TransferResult = EFI_USB_ERR_SYSTEM;

  OldTpl = gBS->RaiseTPL (MTKMUSB_TPL);

  MusbUpdatePortStatus (Hc);
  if (!Hc->HostStarted) {
    Status = EFI_DEVICE_ERROR;
  } else if (!MusbDeviceConnected (Hc)) {
    *TransferResult = EFI_USB_ERR_NOTEXECUTE;
    Status          = EFI_DEVICE_ERROR;
  } else {
    Status = MusbEpTransfer (
               Hc,
               MTKMUSB_BULK_EP,
               DeviceAddress,
               EndPointAddress,
               DeviceSpeed,
               MaximumPacketLength,
               USB_ENDPOINT_INTERRUPT,
               1,
               DataToggle,
               Data,
               DataLength,
               TimeoutUs,
               Translator,
               TransferResult
               );
  }

  gBS->RestoreTPL (OldTpl);

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_VERBOSE, "MtkMusb: interrupt transfer error %r, result 0x%x\n", Status, *TransferResult));
  }

  return Status;
}

/**
  IsochronousTransfer: not supported (PIO host without isochronous scheduling).
**/
STATIC
EFI_STATUS
EFIAPI
MusbIsochronousTransfer (
  IN     EFI_USB2_HC_PROTOCOL                *This,
  IN     UINT8                               DeviceAddress,
  IN     UINT8                               EndPointAddress,
  IN     UINT8                               DeviceSpeed,
  IN     UINTN                               MaximumPacketLength,
  IN     UINT8                               DataBuffersNumber,
  IN OUT VOID                                *Data[EFI_USB_MAX_ISO_BUFFER_NUM],
  IN     UINTN                               DataLength,
  IN     EFI_USB2_HC_TRANSACTION_TRANSLATOR  *Translator,
  OUT    UINT32                              *TransferResult
  )
{
  (VOID)This;
  (VOID)DeviceAddress;
  (VOID)EndPointAddress;
  (VOID)DeviceSpeed;
  (VOID)MaximumPacketLength;
  (VOID)DataBuffersNumber;
  (VOID)Data;
  (VOID)DataLength;
  (VOID)Translator;
  if (TransferResult != NULL) {
    *TransferResult = EFI_USB_ERR_NOTEXECUTE;
  }

  return EFI_UNSUPPORTED;
}

/**
  AsyncIsochronousTransfer: not supported.
**/
STATIC
EFI_STATUS
EFIAPI
MusbAsyncIsochronousTransfer (
  IN     EFI_USB2_HC_PROTOCOL                 *This,
  IN     UINT8                                DeviceAddress,
  IN     UINT8                                EndPointAddress,
  IN     UINT8                                DeviceSpeed,
  IN     UINTN                                MaximumPacketLength,
  IN     UINT8                                DataBuffersNumber,
  IN OUT VOID                                 *Data[EFI_USB_MAX_ISO_BUFFER_NUM],
  IN     UINTN                                DataLength,
  IN     EFI_USB2_HC_TRANSACTION_TRANSLATOR   *Translator,
  IN     EFI_ASYNC_USB_TRANSFER_CALLBACK      IsochronousCallBack,
  IN     VOID                                 *Context OPTIONAL
  )
{
  (VOID)This;
  (VOID)DeviceAddress;
  (VOID)EndPointAddress;
  (VOID)DeviceSpeed;
  (VOID)MaximumPacketLength;
  (VOID)DataBuffersNumber;
  (VOID)Data;
  (VOID)DataLength;
  (VOID)Translator;
  (VOID)IsochronousCallBack;
  (VOID)Context;
  return EFI_UNSUPPORTED;
}

//
// ---------------------------------------------------------------------------
// EFI_USB2_HC_PROTOCOL: root hub port
// ---------------------------------------------------------------------------
//

/**
  GetRootHubPortStatus for the single root port.
**/
STATIC
EFI_STATUS
EFIAPI
MusbGetRootHubPortStatus (
  IN   EFI_USB2_HC_PROTOCOL  *This,
  IN   UINT8                 PortNumber,
  OUT  EFI_USB_PORT_STATUS   *PortStatus
  )
{
  MTKMUSB_HC_DEV  *Hc;
  EFI_TPL         OldTpl;

  if (PortStatus == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (PortNumber != 0) {
    return EFI_INVALID_PARAMETER;
  }

  Hc     = MTKMUSB_HC_FROM_THIS (This);
  OldTpl = gBS->RaiseTPL (MTKMUSB_TPL);

  MusbUpdatePortStatus (Hc);
  PortStatus->PortStatus       = Hc->PortStatus;
  PortStatus->PortChangeStatus = Hc->PortChange;

  gBS->RestoreTPL (OldTpl);
  return EFI_SUCCESS;
}

STATIC
VOID
MusbPortResetStart (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  UINT8  Power;

  //
  // Keep the upper four POWER bits (ISOUPDATE, SOFTCONN, HSENAB, ENSUSPEND)
  // and drive reset on the bus.
  //
  Power = MusbRead8 (Hc, MUSB_POWER);
  MusbWrite8 (Hc, MUSB_POWER, (UINT8)((Power & 0xF0) | MUSB_POWER_RESET));

  Hc->PortStatus     = (UINT16)((Hc->PortStatus | USB_PORT_STAT_RESET | USB_PORT_STAT_CONNECTION) & (UINT16)~USB_PORT_STAT_ENABLE);
  Hc->DeviceHighSpeed = FALSE;
  Hc->DeviceLowSpeed  = FALSE;
}

STATIC
VOID
MusbPortResetEnd (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  UINT8  Power;
  UINT8  Devctl;

  Power = MusbRead8 (Hc, MUSB_POWER);
  MusbWrite8 (Hc, MUSB_POWER, (UINT8)(Power & (UINT8)~MUSB_POWER_RESET));

  //
  // Speed after reset: POWER.HSMODE for high speed, otherwise DEVCTL.LSDEV
  // tells low from full speed.
  //
  Power    = MusbRead8 (Hc, MUSB_POWER);
  Devctl   = MusbRead8 (Hc, MUSB_DEVCTL);
  Hc->DeviceHighSpeed = ((Power & MUSB_POWER_HSMODE) != 0);
  Hc->DeviceLowSpeed  = (!Hc->DeviceHighSpeed && ((Devctl & MUSB_DEVCTL_LSDEV) != 0));

  Hc->PortStatus &= (UINT16)~(USB_PORT_STAT_RESET | USB_PORT_STAT_LOW_SPEED | USB_PORT_STAT_HIGH_SPEED);
  if (Hc->DeviceHighSpeed) {
    Hc->PortStatus |= USB_PORT_STAT_HIGH_SPEED;
  } else if (Hc->DeviceLowSpeed) {
    Hc->PortStatus |= USB_PORT_STAT_LOW_SPEED;
  }

  Hc->PortStatus |= USB_PORT_STAT_ENABLE;
  Hc->PortChange |= (UINT16)(USB_PORT_STAT_C_RESET | USB_PORT_STAT_C_ENABLE);

  //
  // Recovery time after reset (U-Boot musb_uboot.c _musb_reset_root_port()).
  //
  gBS->Stall (Hc->DeviceLowSpeed ? MTKMUSB_RESET_RECOVERY_LS_US : MTKMUSB_RESET_RECOVERY_US);

  MusbHandleEvents (Hc);
}

/**
  SetRootHubPortFeature: power, reset, suspend and owner.
**/
STATIC
EFI_STATUS
EFIAPI
MusbSetRootHubPortFeature (
  IN EFI_USB2_HC_PROTOCOL  *This,
  IN UINT8                 PortNumber,
  IN EFI_USB_PORT_FEATURE  PortFeature
  )
{
  MTKMUSB_HC_DEV  *Hc;
  EFI_TPL         OldTpl;
  EFI_STATUS      Status;
  UINT8           Power;

  if (PortNumber != 0) {
    return EFI_INVALID_PARAMETER;
  }

  Hc     = MTKMUSB_HC_FROM_THIS (This);
  Status = EFI_SUCCESS;

  OldTpl = gBS->RaiseTPL (MTKMUSB_TPL);

  switch (PortFeature) {
    case EfiUsbPortPower:
      //
      // VBUS is switched on when the driver starts; remember the state.
      //
      Hc->PortStatus |= USB_PORT_STAT_POWER;
      break;

    case EfiUsbPortReset:
      if (!Hc->HostStarted) {
        Status = EFI_DEVICE_ERROR;
        break;
      }

      MusbUpdatePortStatus (Hc);
      MusbPortResetStart (Hc);
      break;

    case EfiUsbPortSuspend:
      Power = MusbRead8 (Hc, MUSB_POWER);
      MusbWrite8 (Hc, MUSB_POWER, (UINT8)(Power | MUSB_POWER_SUSPENDM));
      Hc->PortStatus |= USB_PORT_STAT_SUSPEND;
      break;

    case EfiUsbPortOwner:
      //
      // No companion controller: the MUSB core handles low/full speed
      // devices itself, so ownership never moves.
      //
      break;

    default:
      Status = EFI_INVALID_PARAMETER;
      break;
  }

  gBS->RestoreTPL (OldTpl);
  return Status;
}

/**
  ClearRootHubPortFeature: enable, suspend (resume), power, reset and the
  change bits.
**/
STATIC
EFI_STATUS
EFIAPI
MusbClearRootHubPortFeature (
  IN EFI_USB2_HC_PROTOCOL  *This,
  IN UINT8                 PortNumber,
  IN EFI_USB_PORT_FEATURE  PortFeature
  )
{
  MTKMUSB_HC_DEV  *Hc;
  EFI_TPL         OldTpl;
  EFI_STATUS      Status;
  UINT8           Power;

  if (PortNumber != 0) {
    return EFI_INVALID_PARAMETER;
  }

  Hc     = MTKMUSB_HC_FROM_THIS (This);
  Status = EFI_SUCCESS;

  OldTpl = gBS->RaiseTPL (MTKMUSB_TPL);

  switch (PortFeature) {
    case EfiUsbPortEnable:
      Hc->PortStatus &= (UINT16)~USB_PORT_STAT_ENABLE;
      break;

    case EfiUsbPortSuspend:
      Power = MusbRead8 (Hc, MUSB_POWER);
      MusbWrite8 (Hc, MUSB_POWER, (UINT8)((Power & (UINT8)~MUSB_POWER_SUSPENDM) | MUSB_POWER_RESUME));
      gBS->Stall (20 * 1000);
      Power = MusbRead8 (Hc, MUSB_POWER);
      MusbWrite8 (Hc, MUSB_POWER, (UINT8)(Power & (UINT8)~MUSB_POWER_RESUME));
      Hc->PortStatus &= (UINT16)~USB_PORT_STAT_SUSPEND;
      Hc->PortChange |= USB_PORT_STAT_C_SUSPEND;
      break;

    case EfiUsbPortPower:
      //
      // The boost stays on (no safe way to drop it for a re-plug), only
      // the reported state changes.
      //
      Hc->PortStatus &= (UINT16)~USB_PORT_STAT_POWER;
      break;

    case EfiUsbPortReset:
      MusbPortResetEnd (Hc);
      break;

    case EfiUsbPortConnectChange:
      Hc->PortChange &= (UINT16)~USB_PORT_STAT_C_CONNECTION;
      break;

    case EfiUsbPortEnableChange:
      Hc->PortChange &= (UINT16)~USB_PORT_STAT_C_ENABLE;
      break;

    case EfiUsbPortSuspendChange:
      Hc->PortChange &= (UINT16)~USB_PORT_STAT_C_SUSPEND;
      break;

    case EfiUsbPortOverCurrentChange:
      Hc->PortChange &= (UINT16)~USB_PORT_STAT_C_OVERCURRENT;
      break;

    case EfiUsbPortResetChange:
      Hc->PortChange &= (UINT16)~USB_PORT_STAT_C_RESET;
      break;

    default:
      Status = EFI_INVALID_PARAMETER;
      break;
  }

  gBS->RestoreTPL (OldTpl);
  return Status;
}

//
// ---------------------------------------------------------------------------
// Driver entry / teardown
// ---------------------------------------------------------------------------
//

STATIC
VOID
EFIAPI
MusbExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  MTKMUSB_HC_DEV  *Hc;
  EFI_TPL         OldTpl;

  (VOID)Event;

  Hc     = (MTKMUSB_HC_DEV *)Context;
  OldTpl = gBS->RaiseTPL (MTKMUSB_TPL);

  gBS->SetTimer (Hc->PollTimer, TimerCancel, 0);
  MusbCancelAllAsync (Hc);
  MusbStopCore (Hc);

  if (Hc->VbusBoostOn) {
    //
    // Leave the port unpowered for whatever boots next; Linux brings its
    // own charger driver up.
    //
    if (EFI_ERROR (Ncp1854EnableOtg (FALSE))) {
      DEBUG ((DEBUG_WARN, "MtkMusb: could not switch the NCP1854 boost off at ExitBootServices\n"));
    }

    Hc->VbusBoostOn = FALSE;
  }

  gBS->RestoreTPL (OldTpl);
}

STATIC
EFI_STATUS
MtkMusbLocateRegions (
  IN OUT MTKMUSB_HC_DEV  *Hc
  )
{
  EFI_MEMORY_REGION_DESCRIPTOR  Region;
  EFI_STATUS                     Status;

  Region.Address = 0;

  Status = LocateMemoryRegionByName (MTKMUSB_REGION_USB, &Region);
  if (!EFI_ERROR (Status) && (Region.Address != 0) && (Region.Length >= MTKMUSB_USB_BASE_SIZE)) {
    Hc->MusbBase = (UINTN)Region.Address;
  } else {
    Hc->MusbBase = MTKMUSB_USB_BASE;
  }

  Status = LocateMemoryRegionByName (MTKMUSB_REGION_PHY, &Region);
  if (!EFI_ERROR (Status) && (Region.Address != 0) && (Region.Length > MTKMUSB_PHY_PORT0_OFFSET)) {
    Hc->PhyBase = (UINTN)Region.Address + MTKMUSB_PHY_PORT0_OFFSET;
  } else {
    Hc->PhyBase = MTKMUSB_PHY_PORT0_BASE;
  }

  Status = LocateMemoryRegionByName (MTKMUSB_REGION_PERI, &Region);
  if (!EFI_ERROR (Status) && (Region.Address != 0)) {
    Hc->PericfgBase = (UINTN)Region.Address;
  } else {
    Hc->PericfgBase = MTKMUSB_PERICFG_BASE;
  }

  Hc->PioBase = 0;
  Status      = LocateMemoryRegionByName (MTKMUSB_REGION_PIO, &Region);
  if (!EFI_ERROR (Status) && (Region.Address != 0)) {
    Hc->PioBase = (UINTN)Region.Address;
  } else {
    DEBUG ((DEBUG_WARN, "MtkMusb: no \"%a\" memory region, GPIO83 mux and ID read skipped\n", MTKMUSB_REGION_PIO));
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
MtkMusbHostDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS      Status;
  MTKMUSB_HC_DEV  *Hc;
  UINT8           EpInfo;
  UINT8           TxCount;
  UINT8           RxCount;
  UINTN           Index;

  Hc = AllocateZeroPool (sizeof (*Hc));
  if (Hc == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Hc->Signature = MTKMUSB_HC_SIGNATURE;
  InitializeListHead (&Hc->AsyncList);

  Hc->Usb2Hc.GetCapability            = MusbGetCapability;
  Hc->Usb2Hc.Reset                    = MusbReset;
  Hc->Usb2Hc.GetState                 = MusbGetState;
  Hc->Usb2Hc.SetState                 = MusbSetState;
  Hc->Usb2Hc.ControlTransfer          = MusbControlTransfer;
  Hc->Usb2Hc.BulkTransfer             = MusbBulkTransfer;
  Hc->Usb2Hc.AsyncInterruptTransfer   = MusbAsyncInterruptTransfer;
  Hc->Usb2Hc.SyncInterruptTransfer    = MusbSyncInterruptTransfer;
  Hc->Usb2Hc.IsochronousTransfer      = MusbIsochronousTransfer;
  Hc->Usb2Hc.AsyncIsochronousTransfer = MusbAsyncIsochronousTransfer;
  Hc->Usb2Hc.GetRootHubPortStatus     = MusbGetRootHubPortStatus;
  Hc->Usb2Hc.SetRootHubPortFeature    = MusbSetRootHubPortFeature;
  Hc->Usb2Hc.ClearRootHubPortFeature  = MusbClearRootHubPortFeature;
  Hc->Usb2Hc.MajorRevision            = 0x02;
  Hc->Usb2Hc.MinorRevision            = 0x00;

  MtkMusbLocateRegions (Hc);

  Hc->PacketBuffer = AllocateZeroPool (MTKMUSB_FIFO_PACKET_MAX);
  if (Hc->PacketBuffer == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
    goto FreeHc;
  }

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, MTKMUSB_TPL, MusbAsyncPoll, Hc, &Hc->PollTimer);
  if (EFI_ERROR (Status)) {
    goto FreeHc;
  }

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  MTKMUSB_TPL,
                  MusbExitBootServices,
                  Hc,
                  &gEfiEventExitBootServicesGuid,
                  &Hc->ExitBootServicesEvent
                  );
  if (EFI_ERROR (Status)) {
    goto FreeHc;
  }

  //
  // Clock first, so the registers below answer.
  //
  MtkMusbEnableClock (Hc);

  EpInfo = MusbRead8 (Hc, MUSB_EPINFO);
  TxCount = (UINT8)((EpInfo & 0x0F) + 1);
  RxCount = (UINT8)(((EpInfo >> 4) & 0x0F) + 1);
  Hc->HwEpCount = (UINT8)((TxCount < RxCount) ? TxCount : RxCount);
  if ((Hc->HwEpCount < 2) || (Hc->HwEpCount > MTKMUSB_EP_COUNT)) {
    Hc->HwEpCount = MTKMUSB_EP_COUNT;
  }

  Hc->EpMask = 0;
  for (Index = 0; Index < Hc->HwEpCount; Index++) {
    Hc->EpMask |= (UINT16)(1 << Index);
  }

  //
  // Interrupt enable for the toggle status registers (as the Linux MediaTek
  // glue does), then the PHY and the host session.
  //
  MusbWrite16 (Hc, MTKMUSB_TXTOGEN, MTKMUSB_TOGGLE_EN_ALL);
  MusbWrite16 (Hc, MTKMUSB_RXTOGEN, MTKMUSB_TOGGLE_EN_ALL);

  MtkMusbPhyInit (Hc);

  Status = MtkMusbMuxDrvvbus (Hc);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "MtkMusb: DRVVBUS mux failed: %r\n", Status));
  }

  //
  // VBUS: the charger's OTG boost.  A failure is not fatal: self-powered
  // devices still work and the keyboard path is simply absent.
  //
  if (EFI_ERROR (MtkMusbVbusBoost (Hc, TRUE))) {
    DEBUG ((DEBUG_ERROR, "MtkMusb: continuing without VBUS boost\n"));
  }

  gBS->Stall (MTKMUSB_VBUS_RISE_DELAY_US);

  Status = MusbStartHost (Hc);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "MtkMusb: host session did not start: %r\n", Status));
    goto FreeHc;
  }

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Hc->Handle,
                  &gEfiDevicePathProtocolGuid,
                  &mMtkMusbDevicePath,
                  &gEfiUsb2HcProtocolGuid,
                  &Hc->Usb2Hc,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    goto FreeHc;
  }

  DEBUG ((
    DEBUG_INFO,
    "MtkMusb: ready (musb 0x%x, phy 0x%x, %u endpoints, hwvers 0x%x, raminfos 0x%x, id pad %u)\n",
    (UINT64)Hc->MusbBase,
    (UINT64)Hc->PhyBase,
    (UINT32)Hc->HwEpCount,
    (UINT32)MusbRead16 (Hc, MUSB_HWVERS),
    (UINT32)MusbRead8 (Hc, MTKMUSB_RAMINFO_REG),
    MtkMusbReadIdPin (Hc)
    ));

  return EFI_SUCCESS;

FreeHc:
  if (Hc->ExitBootServicesEvent != NULL) {
    gBS->CloseEvent (Hc->ExitBootServicesEvent);
  }

  if (Hc->PollTimer != NULL) {
    gBS->CloseEvent (Hc->PollTimer);
  }

  if (Hc->PacketBuffer != NULL) {
    FreePool (Hc->PacketBuffer);
  }

  if (Hc->VbusBoostOn) {
    Ncp1854EnableOtg (FALSE);
  }

  FreePool (Hc);
  return Status;
}
