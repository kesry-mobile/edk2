/** @file
  MtkMusbRegs.h

  Register definitions for the MediaTek MT6735 / MT6737T (V168) MUSB
  (Mentor Graphics Inventra) dual-role controller, its MediaTek wrapper, the
  T-PHY v1 USB2 port bank and the few pericfg / GPIO / I2C facts the host
  driver needs.

  Every block states where its values come from.  Abbreviations used in the
  "Source" lines:

    [MAINLINE]  Linux mainline, drivers/usb/musb/musb_regs.h, musb_core.c,
                musb_host.c and mediatek.c (the V168 tree keeps measured
                notes on this phone in mediatek.c)
    [VENDOR]    MediaTek kernel 3.10 for MT6735, drivers/misc/mediatek/usb20/
                mtk_musb_reg.h, mt6735/usb20.c, mt6735/usb20_host.c
    [PHY]       Linux mainline drivers/phy/mediatek/phy-mtk-tphy.c, T-PHY v1
                bank layout ("mediatek,mt6735-tphy", "generic-tphy-v1")
    [CLK]       Linux mainline drivers/clk/mediatek/clk-mt6735-pericfg.c and
                include/dt-bindings/clock/mediatek,mt6735-pericfg.h
    [DTS]       mt6735.dtsi / mt6735-v168-min.dts of the V168 kernel tree
    [LK]        Vendor LK (SoCXin/MT6737, linux/bootloader/lk/platform/mt6735)
    [PINCTRL]   Linux mainline drivers/pinctrl/mediatek/pinctrl-mt6735.c and
                pinctrl-mtk-common-v2.c (MT6735 GPIO register layout)
    [INFERRED]  Not read from any source; derived or assumed, see RISKS.md

  Register offsets that come from the Mentor core are identical in every MUSB
  implementation; where MediaTek differs from the Mentor map it is said so.

  Copyright (c) 2026, V168 port contributors
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef __MTK_MUSB_REGS_H__
#define __MTK_MUSB_REGS_H__

//
// --------------------------------------------------------------------------
// Platform addresses
// --------------------------------------------------------------------------
//

//
// MUSB controller (MAC + MediaTek wrapper).  [DTS] usb@11200000, 0x1000 bytes.
// The V168 memory map ("USB Controller") maps 0x11200000..0x1120FFFF, which
// covers the 0x480 bus-control block as well.
//
#define MTKMUSB_USB_BASE          0x11200000
#define MTKMUSB_USB_BASE_SIZE     0x10000

//
// USB2 PHY ("sif") block and the per-port banks.  [DTS] phy@11210000 with
// four ports at 0x11210800, 0x11210900, 0x11210A00, 0x11210B00; the controller
// is wired to port 0.  [VENDOR] USB_SIF_BASE + 0x800.
//
#define MTKMUSB_PHY_BASE          0x11210000
#define MTKMUSB_PHY_PORT0_OFFSET  0x800
#define MTKMUSB_PHY_PORT0_BASE    (MTKMUSB_PHY_BASE + MTKMUSB_PHY_PORT0_OFFSET)
#define MTKMUSB_PHY_PORT_SIZE     0x100

//
// Pericfg: clock gates and resets of the peripheral bus.
//
#define MTKMUSB_PERICFG_BASE      0x10002000

//
// I2C1 controller the charger IC hangs on.  [DTS] i2c@11008000 (first reg
// entry, 0x70 bytes) and 0x11000200 (APDMA register block, 0x80 bytes).
// Used only for the VBUS boost; see the NCP1854 block at the end.
//
#define MTKMUSB_I2C1_BASE         0x11008000
#define MTKMUSB_I2C1_APDMA_BASE   0x11000200

//
// --------------------------------------------------------------------------
// Pericfg bits
// --------------------------------------------------------------------------
//

// [CLK] PERI_GLOBALCON_RST0 / RST1 / PDN0_SET / PDN0_CLR / PDN0_STA
#define MTKMUSB_PERICFG_RST0        0x00
#define MTKMUSB_PERICFG_PDN0_SET    0x08   // write 1 = power down (gate off)
#define MTKMUSB_PERICFG_PDN0_CLR    0x10   // write 1 = enable the gate
#define MTKMUSB_PERICFG_PDN0_STA    0x18   // 1 = gated

// CLK_PERI_USB0: gate 10 of PDN0 ("usb0", parent "usb20_sel").  [CLK]
// [VENDOR] MT_CG_PERI_USB0 = 10 + 32 (bank 1, bit 10) agrees.
#define MTKMUSB_PERICFG_USB0_GATE_BIT   10

// [CLK] MT6735_PERI_RST0_USB = reset 28 of RST0 (assert = set bit,
// deassert = clear bit).  [LK] musb_otg_reset_usb() in the vendor kernel's
// otg path uses bit 29 instead ("reset all of the USB IP, including PHY and
// MAC").  The two sources disagree; the driver does not touch the reset by
// default.  See RISKS.md.
#define MTKMUSB_PERICFG_USB0_RST_BIT_MAINLINE   28
#define MTKMUSB_PERICFG_USB0_RST_BIT_VENDOR_OTG 29

// CLK_PERI_I2C1 = gate 24, CLK_PERI_APDMA = gate 12 (only needed by a future
// I2C driver).  [CLK]
#define MTKMUSB_PERICFG_I2C1_GATE_BIT   24
#define MTKMUSB_PERICFG_APDMA_GATE_BIT  12

//
// --------------------------------------------------------------------------
// MT6735 pinctrl (GPIO) register layout
// --------------------------------------------------------------------------
//
// The upstream MediaTekPkg GpioDxe / GpioImplLib encode the MT6768/MT6789
// layout (4 bits per pin, 8 pins per 0x10 register, set/reset register
// pairs).  That is wrong for MT6735, so this driver talks to the pinctrl
// block directly:
//
//   [PINCTRL] Linux mainline drivers/pinctrl/mediatek/pinctrl-mt6735.c
//             mt6735_pin_dir_range / _di_range / _do_range / _mode_range and
//             the field maths in pinctrl-mtk-common-v2.c mtk_hw_pin_field_lookup():
//                 bits   = s_bit + (pin - s_pin) * width
//                 offset = s_addr + x_addrs * (bits / 32)
//                 bitpos = bits % 32
//
// Base: 0x10211000 ("gpio", 0x800 bytes).  [DTS] pin-controller@10211000.
//
#define MTKMUSB_PINCTRL_BASE        0x10211000

// Direction / data registers: one bit per pin, 32 pins per 0x10.
//   PIN_FIELD(0, 203, GPIO_x, 0x10, 0, 1): offset = base + 0x10 * (pin / 32),
//   bit = pin % 32.
// Direction bit: 0 = input (MTK_INPUT), 1 = output (MTK_OUTPUT).
#define MTKMUSB_PIO_DIR_OFFSET      0x000
#define MTKMUSB_PIO_DOUT_OFFSET     0x100
#define MTKMUSB_PIO_DIN_OFFSET      0x200
#define MTKMUSB_PIO_BANK_OFFSET(Pin) ((Pin) / 32 * 0x10)
#define MTKMUSB_PIO_BANK_BIT(Pin)   ((Pin) % 32)

// Mode registers: 3 bits per pin, 10 pins per 0x10 register.  Pins 0..4 of a
// register sit in bits 0..14, pins 5..9 in bits 16..30:
//   PIN_FIELD(10n,     10n + 4,  GPIO_MODE(n+1), 0,  0, 3)
//   PIN_FIELD(10n + 5, 10n + 9,  GPIO_MODE(n+1), 0, 16, 3)
//   GPIO_MODE1 = 0x300, GPIO_MODE(n+1) = 0x300 + n * 0x10
// hence for any pin:
//   register = 0x300 + (pin / 10) * 0x10
//   bitpos   = (pin % 10 < 5) ? (pin % 10) * 3 : 16 + (pin % 10 - 5) * 3
// There are no set/reset registers: a plain read-modify-write.
#define MTKMUSB_PIO_MODE_BASE_OFFSET   0x300
#define MTKMUSB_PIO_MODE_REG_OFFSET(Pin)  \
  (MTKMUSB_PIO_MODE_BASE_OFFSET + ((Pin) / 10) * 0x10)
#define MTKMUSB_PIO_MODE_BIT(Pin)  \
  ((((Pin) % 10) < 5) ? (((Pin) % 10) * 3) : (16 + (((Pin) % 10) - 5) * 3))
#define MTKMUSB_PIO_MODE_WIDTH      3
#define MTKMUSB_PIO_MODE_MASK       0x7

// DRVVBUS output of the MUSB, muxed on GPIO83 as function 2.
// [DTS] usb_otg_pins / vbus-pins, PINMUX_GPIO83__FUNC_USB_DRVVBUS
// [VENDOR] drvvbus_gpio = <83 2>; the V168 tree measured pin 83 as
// "20001110" (mode 2) under the vendor kernel.
// Derived with the rules above: 83 / 10 = 8 -> GPIO_MODE9 at 0x380,
// 83 % 10 = 3 -> bits 11:9 (bit 9).
#define MTKMUSB_DRVVBUS_PIN            83
#define MTKMUSB_DRVVBUS_PIN_MODE       2
#define MTKMUSB_DRVVBUS_MODE_REG_OFFSET  MTKMUSB_PIO_MODE_REG_OFFSET (MTKMUSB_DRVVBUS_PIN)   // 0x380
#define MTKMUSB_DRVVBUS_MODE_BIT         MTKMUSB_PIO_MODE_BIT (MTKMUSB_DRVVBUS_PIN)          // 9

// OTG ID input on GPIO0 function 1.  [DTS] id-pins / id-gpios = <&pio 0 ...>
// [VENDOR] iddig_gpio = <0 1>.  The host driver does not need it: the PHY's
// IDDIG is forced by software (see U2PHYDTM1).  The pad level is read for
// diagnostics from the data-in register: GPIO0 -> 0x200, bit 0 (valid only
// while the pin is an enabled input).
#define MTKMUSB_IDDIG_PIN            0
#define MTKMUSB_IDDIG_PIN_MODE       1
#define MTKMUSB_IDDIG_DIN_REG_OFFSET (MTKMUSB_PIO_DIN_OFFSET + MTKMUSB_PIO_BANK_OFFSET (MTKMUSB_IDDIG_PIN))  // 0x200
#define MTKMUSB_IDDIG_DIN_BIT        MTKMUSB_PIO_BANK_BIT (MTKMUSB_IDDIG_PIN)                           // 0

// I2C1 pins (only for the NCP1854 / I2C library, listed for completeness).
// [DTS] i2c1_default: PINMUX_GPIO49__FUNC_SDA1, PINMUX_GPIO50__FUNC_SCL1
#define MTKMUSB_I2C1_SDA_PIN       49
#define MTKMUSB_I2C1_SCL_PIN       50

//
// --------------------------------------------------------------------------
// MUSB core: common registers (offsets from MTKMUSB_USB_BASE)
// Identical to the Mentor map.  [MAINLINE] musb_regs.h, [VENDOR] mtk_musb_reg.h
// --------------------------------------------------------------------------
//

#define MUSB_FADDR        0x00   // 8-bit  function address (peripheral mode)
#define MUSB_POWER        0x01   // 8-bit
#define MUSB_INTRTX       0x02   // 16-bit write-1-to-clear
#define MUSB_INTRRX       0x04   // 16-bit write-1-to-clear
#define MUSB_INTRTXE      0x06   // 16-bit
#define MUSB_INTRRXE      0x08   // 16-bit
#define MUSB_INTRUSB      0x0A   // 8-bit  write-1-to-clear
#define MUSB_INTRUSBE     0x0B   // 8-bit
#define MUSB_FRAME        0x0C   // 16-bit
#define MUSB_INDEX        0x0E   // 8-bit  selects the endpoint register bank
#define MUSB_TESTMODE     0x0F   // 8-bit

#define MUSB_DEVCTL       0x60   // 8-bit
#define MUSB_TXFIFOSZ     0x62   // 8-bit, accessed through INDEX
#define MUSB_RXFIFOSZ     0x63   // 8-bit, accessed through INDEX
#define MUSB_TXFIFOADD    0x64   // 16-bit, accessed through INDEX
#define MUSB_RXFIFOADD    0x66   // 16-bit, accessed through INDEX
#define MUSB_HWVERS       0x6C   // 16-bit RTL version
#define MUSB_EPINFO       0x78   // 8-bit: [3:0] TX endpoints - 1, [7:4] RX endpoints - 1
#define MTKMUSB_RAMINFO_REG  0x79   // 8-bit FIFO RAM size code (meaning per Mentor guide)

// MUSB_POWER bits
#define MUSB_POWER_ISOUPDATE  0x80
#define MUSB_POWER_SOFTCONN   0x40
#define MUSB_POWER_HSENAB     0x20
#define MUSB_POWER_HSMODE     0x10
#define MUSB_POWER_RESET      0x08
#define MUSB_POWER_RESUME     0x04
#define MUSB_POWER_SUSPENDM   0x02
#define MUSB_POWER_ENSUSPEND  0x01

// MUSB_INTRUSB / MUSB_INTRUSBE bits
#define MUSB_INTR_SUSPEND     0x01
#define MUSB_INTR_RESUME      0x02
#define MUSB_INTR_RESET       0x04   // bus reset (peripheral) / babble (host)
#define MUSB_INTR_BABBLE      0x04
#define MUSB_INTR_SOF         0x08
#define MUSB_INTR_CONNECT     0x10
#define MUSB_INTR_DISCONNECT  0x20
#define MUSB_INTR_SESSREQ     0x40
#define MUSB_INTR_VBUSERROR   0x80

// MUSB_DEVCTL bits
#define MUSB_DEVCTL_BDEVICE   0x80
#define MUSB_DEVCTL_FSDEV     0x40   // full-speed (or high-speed) device attached
#define MUSB_DEVCTL_LSDEV     0x20   // low-speed device attached
#define MUSB_DEVCTL_VBUS      0x18
#define MUSB_DEVCTL_VBUS_SHIFT  3
#define MUSB_DEVCTL_HM        0x04   // host mode latched
#define MUSB_DEVCTL_HR        0x02   // host request
#define MUSB_DEVCTL_SESSION   0x01

// FIFO size register encoding.  [MAINLINE] musb_core.c fifo_setup():
// size code = log2(bytes) - 3; the address register holds offset >> 3.
#define MUSB_FIFOSZ_DPB          0x10
#define MUSB_FIFOSZ_SIZE         0x0f
#define MTKMUSB_FIFOSZ_64        0x03
#define MTKMUSB_FIFOSZ_512       0x06
#define MTKMUSB_FIFOSZ_1024      0x07

// The per-endpoint FIFO appears in the CPU address space here.
// [MAINLINE] musb_default_fifo_offset(), [VENDOR] MUSB_FIFO_OFFSET.
#define MUSB_FIFO_OFFSET(Ep)     (0x20 + ((Ep) * 4))

//
// --------------------------------------------------------------------------
// MUSB core: endpoint register bank, INDEX model
// --------------------------------------------------------------------------
//
// The MT6735 is accessed with the original "indexed" model: write the
// endpoint number to MUSB_INDEX, then use the bank at 0x10..0x1F.
//   [VENDOR] musb_core.h: MUSB_EP_OFFSET = MUSB_INDEXED_OFFSET, musb_ep_select()
//           writes MUSB_INDEX.
//   [U-BOOT] drivers/usb/musb-new/musb_core.h selects the same model unless
//           MUSB_FLAT_REG is defined (it is not for mt6735.c).
//   [MAINLINE] mediatek.c does not set MUSB_INDEXED_EP and therefore uses the
//           "flat" model (0x100 + 0x10 * ep).  Both windows exist on the core
//           and the Linux driver works on this phone with the flat model; the
//           UEFI driver uses the indexed model because the vendor code does.
//
#define MUSB_EP_REG_BASE          0x10

#define MUSB_TXMAXP      0x00   // 16-bit
#define MUSB_TXCSR       0x02   // 16-bit
#define MUSB_CSR0        MUSB_TXCSR   // EP0 reuses TXCSR
#define MUSB_RXMAXP      0x04   // 16-bit
#define MUSB_RXCSR       0x06   // 16-bit
#define MUSB_RXCOUNT     0x08   // 16-bit
#define MUSB_COUNT0      MUSB_RXCOUNT  // EP0: low byte only
#define MUSB_TXTYPE      0x0A   // 8-bit
#define MUSB_TYPE0       MUSB_TXTYPE   // EP0: speed only
#define MUSB_TXINTERVAL  0x0B   // 8-bit (NAK limit for bulk / control)
#define MUSB_NAKLIMIT0   MUSB_TXINTERVAL   // EP0
#define MUSB_RXTYPE      0x0C   // 8-bit
#define MUSB_RXINTERVAL  0x0D   // 8-bit
#define MUSB_FIFOSIZE    0x0F   // 8-bit
#define MUSB_CONFIGDATA  MUSB_FIFOSIZE    // EP0 (INDEX = 0)

//
// CSR0 in host mode
//
#define MUSB_CSR0_FLUSHFIFO        0x0100
#define MUSB_CSR0_H_DIS_PING       0x0800
#define MUSB_CSR0_H_WR_DATATOGGLE  0x0400
#define MUSB_CSR0_H_DATATOGGLE     0x0200
#define MUSB_CSR0_H_NAKTIMEOUT     0x0080
#define MUSB_CSR0_H_STATUSPKT      0x0040
#define MUSB_CSR0_H_REQPKT         0x0020
#define MUSB_CSR0_H_ERROR          0x0010
#define MUSB_CSR0_H_SETUPPKT       0x0008
#define MUSB_CSR0_H_RXSTALL        0x0004
#define MUSB_CSR0_TXPKTRDY         0x0002
#define MUSB_CSR0_RXPKTRDY         0x0001

// Bits that are cleared by writing 0 and left alone by writing 1.  Every
// read-modify-write of a CSR must OR these in so it does not clear them
// by accident.  [MAINLINE] musb_regs.h MUSB_CSR0_H_WZC_BITS.
#define MUSB_CSR0_H_WZC_BITS  \
  (MUSB_CSR0_H_NAKTIMEOUT | MUSB_CSR0_H_RXSTALL | MUSB_CSR0_RXPKTRDY)

//
// TXTYPE / RXTYPE / TYPE0
//   bits 7:6 speed: 01 = high, 10 = full, 11 = low
//   bits 5:4 protocol: 0 control, 1 isochronous, 2 bulk, 3 interrupt
//   bits 3:0 endpoint number (zero for TYPE0)
// [MAINLINE] musb_host.c musb_urb_enqueue() precomputes exactly this.
//
#define MUSB_TYPE_SPEED        0xC0
#define MUSB_TYPE_SPEED_SHIFT  6
#define MUSB_TYPE_PROTO        0x30
#define MUSB_TYPE_PROTO_SHIFT  4
#define MUSB_TYPE_REMOTE_END   0x0F

#define MUSB_SPEED_CODE_HIGH  0x40
#define MUSB_SPEED_CODE_FULL  0x80
#define MUSB_SPEED_CODE_LOW   0xC0

#define MUSB_PROTO_INTERRUPT  0x30
#define MUSB_PROTO_BULK       0x20

//
// TXCSR (host mode OUT direction)
//
#define MUSB_TXCSR_AUTOSET          0x8000
#define MUSB_TXCSR_DMAENAB          0x1000
#define MUSB_TXCSR_FRCDATATOG       0x0800
#define MUSB_TXCSR_DMAMODE          0x0400
#define MUSB_TXCSR_MODE             0x2000   // 1 = transmit (host OUT)
#define MUSB_TXCSR_H_WR_DATATOGGLE  0x0200
#define MUSB_TXCSR_H_DATATOGGLE     0x0100
#define MUSB_TXCSR_H_NAKTIMEOUT     0x0080
#define MUSB_TXCSR_CLRDATATOG       0x0040
#define MUSB_TXCSR_H_RXSTALL        0x0020
#define MUSB_TXCSR_H_ERROR          0x0004
#define MUSB_TXCSR_FLUSHFIFO        0x0008
#define MUSB_TXCSR_FIFONOTEMPTY     0x0002
#define MUSB_TXCSR_TXPKTRDY         0x0001

#define MUSB_TXCSR_H_WZC_BITS  \
  (MUSB_TXCSR_H_NAKTIMEOUT | MUSB_TXCSR_H_RXSTALL | MUSB_TXCSR_H_ERROR | MUSB_TXCSR_FIFONOTEMPTY)

//
// RXCSR (host mode IN direction)
//
#define MUSB_RXCSR_AUTOCLEAR        0x8000
#define MUSB_RXCSR_DMAENAB          0x2000
#define MUSB_RXCSR_DISNYET          0x1000   // no NYET handshakes (interrupt IN)
#define MUSB_RXCSR_DMAMODE          0x0800
#define MUSB_RXCSR_INCOMPRX         0x0100
#define MUSB_RXCSR_CLRDATATOG       0x0080
#define MUSB_RXCSR_FLUSHFIFO        0x0010
#define MUSB_RXCSR_DATAERROR        0x0008   // NAK limit reached
#define MUSB_RXCSR_FIFOFULL         0x0002
#define MUSB_RXCSR_RXPKTRDY         0x0001
#define MUSB_RXCSR_H_AUTOREQ        0x4000
#define MUSB_RXCSR_H_WR_DATATOGGLE  0x0400
#define MUSB_RXCSR_H_DATATOGGLE     0x0200
#define MUSB_RXCSR_H_RXSTALL        0x0040
#define MUSB_RXCSR_H_REQPKT         0x0020
#define MUSB_RXCSR_H_ERROR          0x0004

#define MUSB_RXCSR_H_WZC_BITS  \
  (MUSB_RXCSR_H_RXSTALL | MUSB_RXCSR_H_ERROR | MUSB_RXCSR_DATAERROR | MUSB_RXCSR_RXPKTRDY)

//
// --------------------------------------------------------------------------
// MediaTek wrapper registers (offsets from MTKMUSB_USB_BASE)
// --------------------------------------------------------------------------
//

// Level-1 interrupt status / mask / polarity.  [MAINLINE] mediatek.c
// USB_L1INTS / USB_L1INTM; [VENDOR] mtk_musb_reg.h (adds L1INTP).
#define MTKMUSB_L1INTS    0x0A0
#define MTKMUSB_L1INTM    0x0A4
#define MTKMUSB_L1INTP    0x0A8

#define MTKMUSB_L1_INT_TX          BIT0
#define MTKMUSB_L1_INT_RX          BIT1
#define MTKMUSB_L1_INT_USBCOM      BIT2
#define MTKMUSB_L1_INT_DMA         BIT3
#define MTKMUSB_L1_INT_IDDIG       BIT9
#define MTKMUSB_L1_INT_DRVVBUS     BIT10

// Bus control registers (host multipoint model): per-endpoint function
// address and hub address / port.  MediaTek places them at 0x480, not at the
// Mentor default 0x80.
//   [MAINLINE] mediatek.c MTK_MUSB_TXFUNCADDR 0x0480 and mtk_musb_busctl_offset()
//   [VENDOR]   mtk_musb_reg.h MUSB_TXFUNCADDR 0x0480 / MUSB_RXFUNCADDR 0x0484,
//              musb_write_txfunaddr() writes 16 bits (address in the low
//              byte), musb_write_txhubaddr() packs hub address (low byte)
//              and hub port (high byte) into the 16-bit word at +2.
//
#define MTKMUSB_BUSCTL_BASE(Ep)     (0x0480 + (8 * (Ep)))
#define MTKMUSB_TXFUNCADDR(Ep)      (MTKMUSB_BUSCTL_BASE (Ep) + 0x00)  // 16-bit
#define MTKMUSB_TXHUBADDR(Ep)       (MTKMUSB_BUSCTL_BASE (Ep) + 0x02)  // 16-bit: addr | port << 8
#define MTKMUSB_RXFUNCADDR(Ep)      (MTKMUSB_BUSCTL_BASE (Ep) + 0x04)  // 16-bit
#define MTKMUSB_RXHUBADDR(Ep)       (MTKMUSB_BUSCTL_BASE (Ep) + 0x06)  // 16-bit: addr | port << 8

// Toggle status / toggle-enable registers.  [MAINLINE] mediatek.c writes
// 0xFFFF to both enable registers in mtk_musb_init(); [VENDOR] mtk_musb_reg.h.
#define MTKMUSB_RXTOG     0x0080
#define MTKMUSB_RXTOGEN   0x0082
#define MTKMUSB_TXTOG     0x0084
#define MTKMUSB_TXTOGEN   0x0086
#define MTKMUSB_TOGGLE_EN_ALL  0xFFFF

// Babble control.  The register sits at 0x74, which the Mentor map calls
// ULPI_REG_DATA; MediaTek uses it for babble handling.
//   [VENDOR] mt6735/musb_core.c musb_start(): "NOISE_STILL_SOF: 1,
//            BABBLE_CLR_EN: 0" -> keep the session and keep sending SOF
//            when a babble is seen: byte |= 0x80, byte &= ~0x40.
//   (mtk_musb_reg.h names the same register MUSB_SWRST with different bit
//   names; that naming matches newer SoCs, not the MT6735 vendor code.)
#define MTKMUSB_BABBLE_CTL          0x74
#define MTKMUSB_BABBLE_NOISE_STILL_SOF  0x80
#define MTKMUSB_BABBLE_CLR_EN       0x40

//
// --------------------------------------------------------------------------
// FIFO RAM layout used by the host driver
// --------------------------------------------------------------------------
//
// [VENDOR] mt6735/usb20_host.c fifo_cfg_host[]: EP1..EP7 transmit and receive
// 512 bytes single-buffered, EP8 transmit 512 / receive 64.  EP0 is the
// fixed 64-byte bidirectional FIFO at offset 0.  [MAINLINE] mediatek.c uses a
// different table (EP6 1024, no EP8) with the same first five endpoints; the
// UEFI driver follows the vendor host table.  Total 7808 bytes.
//
#define MTKMUSB_MAX_EP           8          // highest endpoint number with a FIFO
#define MTKMUSB_EP_COUNT         (MTKMUSB_MAX_EP + 1)
#define MTKMUSB_BULK_EP          1          // EP1 reserved for bulk (synchronous)
#define MTKMUSB_FIFO_EP0_SIZE    64
#define MTKMUSB_FIFO_PACKET_MAX  512       // largest single packet the layout can hold

//
// --------------------------------------------------------------------------
// T-PHY v1 USB2 port bank (offsets from the port base, 0x11210800)
// --------------------------------------------------------------------------
//

#define MTKMUSB_U2PHYACR0     0x000
#define MTKMUSB_U2PHYACR1     0x004
#define MTKMUSB_U2PHYACR2     0x008
#define MTKMUSB_U2PHYACR4     0x020
#define MTKMUSB_U2PHYACR5     0x014
#define MTKMUSB_U2PHYACR6     0x018
#define MTKMUSB_U2PHYDTM0     0x068
#define MTKMUSB_U2PHYDTM1     0x06C
#define MTKMUSB_U2PHYDCR0     0x060

// U2PHYACR0
#define MTKMUSB_PA0_RG_USB20_INTR_EN      BIT5   // internal reference enable (PHY u2_phy_instance_init)
// U2PHYACR4
#define MTKMUSB_P2C_RG_USB20_GPIO_CTL     BIT9
#define MTKMUSB_P2C_USB20_GPIO_MODE       BIT8
#define MTKMUSB_P2C_U2_GPIO_CTR_MSK       (MTKMUSB_P2C_RG_USB20_GPIO_CTL | MTKMUSB_P2C_USB20_GPIO_MODE)
// U2PHYACR5
#define MTKMUSB_PA5_RG_U2_HSTX_SRCAL_EN   BIT15
#define MTKMUSB_PA5_RG_U2_HSTX_SRCTRL     (0x7 << 12)
#define MTKMUSB_PA5_RG_U2_HS_100U_U3_EN   BIT11
// U2PHYACR6
#define MTKMUSB_PA6_RG_U2_PRE_EMP         (0x3 << 30)
#define MTKMUSB_PA6_RG_U2_BC11_SW_EN      BIT23
#define MTKMUSB_PA6_RG_U2_OTG_VBUSCMP_EN  BIT20
#define MTKMUSB_PA6_RG_USB20_DP_100K_MODE BIT18   // [VENDOR] usb20_phy.c "rg_usb20_dp_100k_mode"
#define MTKMUSB_PA6_USB20_DP_100K_EN      BIT17   // [VENDOR] "USB20_DP_100K_EN"
#define MTKMUSB_PA6_RG_USB20_DM_100K_EN   BIT16   // [VENDOR] "RG_USB20_DM_100K_EN"
#define MTKMUSB_PA6_RG_U2_DISCTH          (0xF << 4)
#define MTKMUSB_PA6_RG_U2_SQTH            (0xF << 0)
#define MTKMUSB_PA6_SQTH_DEFAULT          2       // [PHY] u2_phy_instance_init(); vendor/LK use 6 (see RISKS.md)

// U2PHYDCR0
#define MTKMUSB_P2C_RG_SIF_U2PLL_FORCE_ON BIT24

// U2PHYDTM0
#define MTKMUSB_P2C_FORCE_UART_EN     BIT26
#define MTKMUSB_P2C_FORCE_DATAIN      BIT23
#define MTKMUSB_P2C_FORCE_DM_PULLDOWN BIT21
#define MTKMUSB_P2C_FORCE_DP_PULLDOWN BIT20
#define MTKMUSB_P2C_FORCE_XCVRSEL     BIT19
#define MTKMUSB_P2C_FORCE_SUSPENDM    BIT18
#define MTKMUSB_P2C_FORCE_TERMSEL     BIT17
#define MTKMUSB_P2C_RG_DATAIN         (0xF << 10)
#define MTKMUSB_P2C_RG_DMPULLDOWN     BIT7
#define MTKMUSB_P2C_RG_DPPULLDOWN     BIT6
#define MTKMUSB_P2C_RG_XCVRSEL        (0x3 << 4)
#define MTKMUSB_P2C_RG_SUSPENDM       BIT3
#define MTKMUSB_P2C_RG_TERMSEL        BIT2
// Everything the PHY init clears in DTM0 (force bits + their values).
#define MTKMUSB_P2C_DTM0_INIT_CLEAR  \
  (MTKMUSB_P2C_FORCE_UART_EN | MTKMUSB_P2C_FORCE_SUSPENDM | MTKMUSB_P2C_FORCE_DATAIN |  \
   MTKMUSB_P2C_FORCE_DM_PULLDOWN | MTKMUSB_P2C_FORCE_DP_PULLDOWN | MTKMUSB_P2C_FORCE_XCVRSEL |  \
   MTKMUSB_P2C_FORCE_TERMSEL | MTKMUSB_P2C_RG_DATAIN | MTKMUSB_P2C_RG_DMPULLDOWN |  \
   MTKMUSB_P2C_RG_DPPULLDOWN | MTKMUSB_P2C_RG_TERMSEL | MTKMUSB_P2C_RG_XCVRSEL)

// U2PHYDTM1: bits 5..0 are the RG values, bits 13..8 are their force
// enables (force bit = RG bit + 8).
//   [PHY] phy-mtk-tphy.c (V168 tree) P2C_* names for the RG bits and the
//   "FORCE_MODE_MASK = GENMASK(13, 8)" note.
//   [VENDOR] usb20_host.c musb_id_pin_work(): idle = SET8(0x6c,0x11),
//   CLR8(0x6c,0x2e), SET8(0x6d,0x3f); host = CLR8(0x6c,0x10), SET8(0x6c,0x2d),
//   SET8(0x6d,0x3f).
#define MTKMUSB_P2C_RG_UART_EN            BIT16
#define MTKMUSB_P2C_RG_IDPULLUP           BIT0
#define MTKMUSB_P2C_RG_IDDIG              BIT1   // 0 = A-side (host)
#define MTKMUSB_P2C_RG_AVALID             BIT2
#define MTKMUSB_P2C_RG_BVALID             BIT3
#define MTKMUSB_P2C_RG_SESSEND            BIT4   // 1 = no session
#define MTKMUSB_P2C_RG_VBUSVALID          BIT5
#define MTKMUSB_P2C_FORCE_MODE_MASK       (0x3F << 8)
#define MTKMUSB_P2C_RG_MODE_MASK          (0x3F << 0)
#define MTKMUSB_P2C_HOST_RG  \
  (MTKMUSB_P2C_RG_IDPULLUP | MTKMUSB_P2C_RG_AVALID | MTKMUSB_P2C_RG_BVALID | MTKMUSB_P2C_RG_VBUSVALID)
#define MTKMUSB_P2C_IDLE_RG  \
  (MTKMUSB_P2C_RG_IDPULLUP | MTKMUSB_P2C_RG_SESSEND)

//
// --------------------------------------------------------------------------
// NCP1854 charger: the only 5 V source for the USB port (VBUS boost)
// --------------------------------------------------------------------------
//
// The charger IC is on I2C1 at 7-bit address 0x36.
//   [DTS] mt6735-v168-min.dts &i2c1 { charger@36 }; usb_con { vbus-supply =
//   <&ncp1854_otg> }.
//   [MAINLINE] ncp1854_charger.c: CTRL1 0x01, CHG_EN bit 6, OTG_EN bit 5;
//   "The chip's reverse boost is the only 5 V source for a downstream
//   device".
//   [LK] ncp1854.c ncp1854_hw_init() calls ncp1854_set_otg_en(0x0), so the
//   boost is OFF when LK hands over.
//
// The host driver does not drive I2C itself.  It calls Ncp1854EnableOtg()
// of the Ncp1854Lib library class (written by the I2C task) after DRVVBUS is
// muxed and before the host session starts.  The constants below document
// what that library has to do and are kept here as the single place where
// the board facts live.
//
#define MTKMUSB_NCP1854_I2C_ADDRESS     0x36
#define MTKMUSB_NCP1854_REG_CTRL1       0x01
#define MTKMUSB_NCP1854_CTRL1_REG_RST   0x80
#define MTKMUSB_NCP1854_CTRL1_CHG_EN    0x40
#define MTKMUSB_NCP1854_CTRL1_OTG_EN    0x20

#endif // __MTK_MUSB_REGS_H__
