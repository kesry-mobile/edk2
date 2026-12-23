## SPDX-License-Identifier: BSD-2-Clause-Patent
##
## 产出 V168BootShim.bin：一页（4096 字节）的 32 位入口 shim，后面直接拼接 EDK2 固件卷。
## 只用 LLVM：汇编 + 取出 .text.shim 段，不需要链接，也不需要 ARM 32 位交叉工具链。
##
## 固件卷入口固定为 0x40201000（kernel_addr 0x40200000 + 一页）。它同时写在
## V168BootShim.S、overlay/Resources/Configs/v168.toml（uefi_fd.base）和
## tools/bootimg.py 里，三处由 tools/bootimg.py 在打包时交叉核对。

CLANG   ?= clang
OBJCOPY ?= llvm-objcopy

SHIM_SIZE ?= 4096
FD_BASE   ?= 40201000

.PHONY: all clean check

all: V168BootShim.bin check

V168BootShim.o: V168BootShim.S
	$(CLANG) --target=armv7a-unknown-none-eabi -march=armv7-a+trustzone -c $< -o $@

V168BootShim.bin: V168BootShim.o
	$(OBJCOPY) -O binary --only-section=.text.shim $< $@
	truncate -s $(SHIM_SIZE) $@

# 自检（全部按 32 位小端字读）：
#   偏移 0x00 = 0xEA000012  AArch32 下跳到 0x50 处的 32 位入口
#   偏移 0x04 = 0x14000004  AArch64 下跳到 0x14 处的 64 位入口
#   文件里含有 0x82000200（ATF 的调用号）和 FD_BASE
# 改了 .S 或参数而另一处没跟上时，构建阶段就会失败。
check: V168BootShim.bin
	@w() { od -An -tx4 -j"$$1" -N4 V168BootShim.bin | tr -d ' \n'; }; \
	test "$$(stat -c %s V168BootShim.bin)" -eq $(SHIM_SIZE) || { echo "::error::shim 大小不是 $(SHIM_SIZE)"; exit 1; }; \
	test "$$(w 0)" = "ea000012" || { echo "::error::shim 偏移 0 不是 0xEA000012（得到 $$(w 0)）"; exit 1; }; \
	test "$$(w 4)" = "14000004" || { echo "::error::shim 偏移 4 不是 0x14000004（得到 $$(w 4)）"; exit 1; }; \
	words="$$(od -An -tx4 V168BootShim.bin | tr -s ' ' | tr '\n' ' ')"; \
	case "$$words" in *" 82000200 "*) ;; *) echo "::error::shim 里没有 0x82000200"; exit 1;; esac; \
	case "$$words" in *" $(FD_BASE) "*) ;; *) echo "::error::shim 里没有 FD_BASE=$(FD_BASE)"; exit 1;; esac; \
	echo "shim OK: entry=0xEA000012/0x14000004, FD_BASE=0x$(FD_BASE), size=$(SHIM_SIZE)"

clean:
	rm -f V168BootShim.o V168BootShim.bin
