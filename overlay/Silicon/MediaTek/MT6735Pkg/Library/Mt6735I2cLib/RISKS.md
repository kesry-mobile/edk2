# RISKS — MT6735 I2C1 (PIO) + NCP1854 OTG (things to confirm on the phone)

Nothing here has been compiled (CI builds) or run on hardware; every item is ordered by how likely it is to bite.

1. **I2C module clock = 13.65 MHz is inferred, not measured.** It assumes axi_sel = syspll_d5 and mainpll = 1092 MHz as LK leaves them; a wrong factor k scales SCL by k (still works for 0.5 ≤ k ≤ 2, fails outside).
   Check: the log line `Ncp1854: axi_sel=…, I2C1 module clock …` must say `axi_sel=2, … 13650000 Hz`; in Linux `grep -E "axi_sel|i2c1" /sys/kernel/debug/clk/clk_summary` should show 218.4 MHz and 13.65 MHz. If transfers time out or NACK, retry with `MT6735_I2C1_MODULE_CLOCK_HZ` doubled / halved before looking elsewhere.
2. **PIO write-read (DIR_CHANGE + RS, FIFO count from FIFO_STAT[7:4]) is proven by LK in PIO and by Linux in DMA, but this exact combination is untested.** LK's write-read does not set CONTROL.RS, Linux's does (DMA).
   Check: read CTRL1 (0x01) of the charger: a value with bit 7 set and bit 6/5 as expected (OTG off, charging on) proves the combined transaction. If pure writes and pure reads work but write-read fails (ACKERR / short read), drop `I2C_CONTROL_RS` from `RunTransaction()` and retry; compare with `i2ctransfer -y 1 w1@0x36 0x01 r1` under Linux.
3. **After an OTG session the charger may stay "off" until a register reset** (Linux ROUND 180: the chip does not re-detect VBUS after OTG; Linux therefore does REG_RST + full re-init). Per the task, disabling OTG here only sets OTG_EN = 0, CHG_EN = 1.
   Check: enable OTG in EDK2, disable it, boot Linux, then look at `ncp1854` / `power_supply` states (phone must charge). The Linux driver re-initialises the chip at probe, so this is expected to recover; if it does not, add REG_RST + the vendor init sequence to the disable path.
4. **REG_RST is assumed to read back as 1** (LK comment). The code never writes it either way, but the read-back check of CTRL1 ignores bit 7 on that assumption.
   Check: read register 0x01 raw: bit 7 = 1 confirms it. If the `CTRL1 write … read back …` error ever appears, compare bit 7 of both values.
5. **Bus recovery reads SDA through the pin's DIN bit while the pin is in I2C mode.** If DIN does not follow the pad in function mode, recovery runs on every init (log: "SDA (GPIO49) is low, clearing the bus"); it is harmless (nine SCL pulses, then the pin mode is restored) but hides a real stuck bus.
   Check: the log must not show the bus-clear line on a normal boot. If SCL/SDA do not idle high, inspect PIO DIR 0x10 bits 17/18 and the pull settings of GPIO49/50; the kernel runs with the same LK settings, so a change here would be a surprise.
6. **The boost cannot start while VBUS is present** (charger plugged in): `Ncp1854EnableOtg(TRUE)` then returns EFI_TIMEOUT after 100 ms by design.
   Check: on battery, the log must show `OTG state 0xd` (or 0xe) within a few ms; with a charger plugged in the `no OTG state … (VBUS present?)` line is expected.
7. **Not compiled yet.** The INFs assume the headers live in `MT6735Pkg` (`[Packages] MT6735Pkg/MT6735Pkg.dec`); fix the package name if they are placed elsewhere. EDK2 treats warnings as errors: check the CI log for `Mt6735I2cLib.c` and `Ncp1854Lib.c` first.
