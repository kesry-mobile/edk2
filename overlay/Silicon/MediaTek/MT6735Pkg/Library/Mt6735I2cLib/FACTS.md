# MT6735 I2C1 (PIO) + NCP1854 OTG — FACTS

Source tags: `[I2C]` kernel `drivers/i2c/busses/i2c-mt65xx.c` · `[DTS]` `arch/arm64/boot/dts/mediatek/mt6735.dtsi`, `mt6735-v168-min.dts` ·
`[CLK-P]` `drivers/clk/mediatek/clk-mt6735-pericfg.c`, `clk-gate.c` · `[CLK-T]` `clk-mt6735-topckgen.c` · `[PINCTL]` `drivers/pinctrl/mediatek/pinctrl-mt6735.c`, `pinctrl-mtk-mt6735.h` ·
`[NCP]` `drivers/power/supply/ncp1854_charger.c` · `[LK]` MT6735 LK `platform/mt6735/mt_i2c.c`, `ncp1854.c` (register facts only, no code taken) · `[PREL]` MT6735 preloader `pll.c` (`temp/edk2-research/lk-mt6735/`) ·
`[VEND]` vendor MT6735 kernel 3.10 `mach/i2c.h`, `i2c/mt6735/mt_i2c.h`; MT6739 LK `include/platform/mt_i2c.h` (fetched copies in `refs/`).

## Binding
- `mt6735.dtsi` `i2c0..i2c`: `compatible = "mediatek,mt6735-i2c", "mediatek,mt8173-i2c"` → `mtk_i2c_of_match` has **no** `mt6735-i2c` entry, so `mt8173_compat` applies `[I2C]`.
- `mt8173_compat`: `regs = mt_i2c_regs_v1`, `dcm = 1`, `auto_restart = 1`, `aux_len_reg = 1`, `timing_adjust = 0`, `ltiming_adjust = 0`, `dma_sync = 0`, `apdma_sync = 0` `[I2C]`.
  - `aux_len_reg = 1`: `TRANSFER_LEN_AUX` (0x6c) is real and holds the read length of a write-read transaction.
  - `timing_adjust = 0`: only `TIMING` and `HS` are programmed; the v1 extended timing registers (0x70…0x88) are not.
- No `clock-frequency` in `mt6735-v168-min.dts` → binding default 100 kHz. I2C1 children: `charger@36` (0x36), `touchscreen@5d` (0x5d) `[DTS]`.

## I2C registers (`mt_i2c_regs_v1`) `[I2C]`
| Register | Offset | Notes |
|---|---|---|
| DATA_PORT | 0x00 | TX/RX byte FIFO, 8 bytes deep (`I2C_FIFO_SIZE` 8 `[VEND]`) |
| SLAVE_ADDR | 0x04 | address << 1, bit 0 = R/W# |
| INTR_MASK / INTR_STAT | 0x08 / 0x0c | status is write-1-to-clear |
| CONTROL | 0x10 | RS bit1, DMA_EN bit2, CLK_EXT_EN bit3, DIR_CHANGE bit4, ACKERR_DET_EN bit5 |
| TRANSFER_LEN / TRANSAC_LEN | 0x14 / 0x18 | bytes of the first message / number of messages |
| DELAY_LEN | 0x1c | 2 (`I2C_DELAY_LEN`) |
| TIMING / HS | 0x20 / 0x48 | `(sample_cnt-1)<<8 \| (step_cnt-1)` / 0 = HS off |
| START | 0x24 | bit 0 = start |
| EXT_CONF | 0x28 | 0x8001 for ≤ 100 kHz (`I2C_ST_START_CON`) |
| FIFO_STAT / FIFO_ADDR_CLR | 0x30 / 0x38 | `[7:4]` = RX byte count `[LK _i2c_deal_result]` / write 1 |
| IO_CONFIG | 0x40 | 0x0003 open drain |
| SOFTRESET / DCM_EN | 0x50 / 0x54 | write 1 / write 0 (`dcm = 1` → `I2C_DCM_DISABLE`) |
| TRANSFER_LEN_AUX | 0x6c | read length of a write-read transaction |

INTR_STAT bits: TRANSAC_COMP bit0, ACKERR bit1, HS_NACKERR bit2, ARB_LOST bit3, RS_TRANSFER bit4 `[I2C]`.
Init sequence = `mtk_i2c_init_hw()` minus the APDMA part: START=0, clear INTR_STAT, SOFTRESET=1, IO_CONFIG, DCM_EN, TIMING, HS, EXT_CONF, CONTROL = CLK_EXT_EN|ACKERR_DET_EN (no DMA_EN in PIO, as in `[LK] _i2c_transfer_interface`), DELAY_LEN `[I2C]`.

## Clock
- "main" clock = pericfg gate `CLK_PERI_I2C1` on `axi_sel`; gates: I2C0..3 = PDN0 bits 23..26 `[CLK-P pericfg_gates]`, `[DTS i2c1 clocks]`.
- pericfg base 0x10002000: `PDN0_SET` 0x08 (write 1 = gate off), `PDN0_CLR` 0x10 (write 1 = gate on), `PDN0_STA` 0x18 (bit 1 = gated) `[CLK-P peri_cg_regs, mtk_clk_gate_ops_setclr]`.
- `clock-div = <16>` `[DTS]`: SCL = (axi_sel / 16) / (2 · sample_cnt · step_cnt), 1 ≤ sample ≤ 8, 1 ≤ step ≤ 64 `[I2C mtk_i2c_calculate_speed]`.
- `axi_sel` = `CLK_CFG_0[2:0]` at topckgen 0x10210000; parents 0 clk26m, 1 syspll1_d2, 2 syspll_d5, 3 syspll1_d4, 4 univpll_d5, 5 univpll2_d2 `[CLK-T axi_sel_parents]`.
- Preloader golden `CLK_CFG_0 = 0x01000002` → axi = syspll_d5 = 1092 MHz / 5 = 218.4 MHz `[PREL]` → I2C divider input **13.65 MHz**; matches the sibling MT6739 LK (`I2C_CLK_RATE 13650` kHz, `refs/lk-mt6739-mt_i2c.h`) and the vendor MT6735 kernel 3.10 (`I2C_CLK_WRAPPER_RATE 13600` kHz) `[VEND]`.
- Result for 13.65 MHz: opt_div = ceil(6.825 MHz / 100 kHz) = 69 → sample 3, step 23 → `TIMING = 0x0216`, SCL = 98.9 kHz.

## Pins `[DTS i2c1_default]`, `[PINCTL]`
- SDA1 = GPIO49 (function 1), SCL1 = GPIO50 (function 1). I2C0: 47/48, I2C2: 51/52, I2C3: 53/54, all function 1.
- pio base 0x10211000. Mode: 3 bits per pin, 10 pins per 0x10 register, register `0x300 + (n/10)*0x10`; `n%10 < 5` → bit `(n%10)*3`, else bit `16 + (n%10-5)*3` `[PINCTL mt6735_pin_mode_range]`.
  → GPIO49: 0x340 bits [30:28]; GPIO50: 0x350 bits [2:0]. Read-modify-write only, no set/reset registers.
- DIR / DOUT / DIN: `0x000 / 0x100 / 0x200 + (n/32)*0x10`, 1 bit per pin `[PINCTL mt6735_pin_dir_range]`.
- The kernel's `i2cN_default` pin group sets `pinmux` only `[DTS]`: pull, drive and direction stay as LK left them (the library does the same).

## One transfer (PIO, polled) `[LK _i2c_write_reg]`, `[I2C mtk_i2c_do_transfer]`
1. CONTROL = CLK_EXT_EN|ACKERR_DET_EN; add DIR_CHANGE|RS for write-read.
2. SLAVE_ADDR = addr<<1 (write and write-read); (addr<<1)|1 for a pure read (`i2c_8bit_addr_from_msg`).
3. Clear INTR_STAT (bits 0-4), FIFO_ADDR_CLR = 1, keep INTR_MASK bits 0-4 masked (polling, `[LK poll_en]`).
4. Write-read: TRANSFER_LEN = n_write, TRANSFER_LEN_AUX = n_read, TRANSAC_LEN = 2. Single: TRANSFER_LEN = n, TRANSAC_LEN = 1.
5. Push the TX bytes into DATA_PORT, `START = 1`.
6. Poll INTR_STAT until TRANSAC_COMP (success), ACKERR/HS_NACKERR/ARB_LOST (error) or 50 ms (timeout); then clear INTR_STAT.
7. Read: pop `FIFO_STAT[7:4]` bytes from DATA_PORT. PIO limit: n_write ≤ 8 and n_read ≤ 8 (LK `I2C_FIFO_SIZE` check).
8. On error: SOFTRESET = 1, SLAVE_ADDR = 0, clear INTR_STAT, FIFO_ADDR_CLR = 1, reprogram `[LK _i2c_deal_result]`.

## NCP1854 (I2C1, 0x36) `[NCP]`
- CTRL1 (0x01): REG_RST bit7, CHG_EN bit6, OTG_EN bit5, FCTRY_MOD bit4, TJ_WARN_OPT bit3, JEITA_OPT bit2, TCHG_RST bit1, INT_MASK bit0.
- STATUS (0x00): STATE[7:4]: 0xb fault, 0xc otg setup, 0xd otg unconfigured, 0xe otg configured, 0xf otg fault.
- Boost on = `CHG_EN = 0` then `OTG_EN = 1` (`ncp1854_otg_enable`: "boost and charger are mutually exclusive"); boost off = `OTG_EN = 0`. No other register is written for the boost and the 0x00–0x12 map has no boost current-limit register `[NCP]`.
- LK leaves `OTG_EN = 0`, `CHG_EN = 1` (`ncp1854_hw_init`, `ncp1854_set_ac_current`) `[LK]`.
- REG_RST reads back as 1 → a read-modify-write must write that bit as 0 `[LK ncp1854_config_interface]`.
- Linux `ncp1854_otg_disable` additionally does REG_RST + full re-init because the chip does not re-detect VBUS after OTG (ROUND 180) `[NCP]`.
