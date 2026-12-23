#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
# 生成 V168 的 ESP 镜像（esp-v168.img）：一个 FAT32 分区镜像，里面是
#
#   EFI/BOOT/BOOTAA64.EFI   GRUB（standalone：配置和所有模块都嵌在里面，不依赖 ESP 上的模块目录，
#                           也不依赖 UEFI 变量——本机的 UEFI 变量第一次启动时是空的）
#   EFI/BOOT/grub.cfg       也放一份在外面，方便在设备上改启动参数（standalone 仍用嵌入的那份，
#                           改外面这份后要重新运行本脚本；见 README）
#   boot/v168.dtb           主线内核的设备树（GRUB 用 devicetree 命令加载）
#   boot/vmlinuz            主线内核的 Image（未压缩；GRUB 的 linux 命令直接加载）
#   EFI/BOOT/refind         预留：以后可以换 rEFInd
#
# 用法（只在 CI / 构建机上运行，项目规则禁止本地编译）：
#   tools/mkesp.sh --grub-standalone tools/grub-standalone.cfg \
#                  --dtb v168.dtb --kernel Image --out out/esp-v168.img [--size-mib 64] [--kernel-cmdline "..."]
#
# 依赖：grub-mkstandalone（Ubuntu: grub-common）、arm64 GRUB 的模块目录（Debian: grub-efi-arm64-bin，
#       装到 /usr/lib/grub/arm64-efi，或用 GRUB_LIB 指到解包出来的目录）、mtools（mcopy）、
#       dosfstools（mkfs.fat）。模块是架构无关的数据，grub-mkstandalone 在 x86_64 主机上就能
#       生成 arm64 的 EFI 文件。
#
# 模块名说明：ext4 由 ext2.mod 提供（GRUB 把 ext2/3/4 放在一起）；devicetree 命令在 fdt.mod 里。
#       Debian 的 arm64 GRUB 没有 devicetree.mod。

set -euo pipefail

GRUB_CFG=""
DTB=""
KERNEL=""
OUT=""
SIZE_MIB=64
CMDLINE="root=PARTLABEL=linux rootfstype=ext4 rootwait rw"

while [ $# -gt 0 ]; do
  case "$1" in
    --grub-standalone) GRUB_CFG="$2"; shift 2;;
    --dtb)             DTB="$2"; shift 2;;
    --kernel)          KERNEL="$2"; shift 2;;
    --out)             OUT="$2"; shift 2;;
    --size-mib)        SIZE_MIB="$2"; shift 2;;
    --kernel-cmdline)  CMDLINE="$2"; shift 2;;
    -h|--help)         sed -n '2,20p' "$0"; exit 0;;
    *) echo "未知参数：$1" >&2; exit 2;;
  esac
done

for f in "$GRUB_CFG" "$DTB" "$KERNEL"; do
  [ -n "$f" ] && [ -f "$f" ] || { echo "::error::缺少文件：$f" >&2; exit 1; }
done
[ -n "$OUT" ] || { echo "::error::需要 --out" >&2; exit 1; }
for tool in grub-mkstandalone mkfs.fat mcopy; do
  command -v "$tool" >/dev/null || { echo "::error::找不到 $tool（Ubuntu: grub-common grub-efi-arm64-bin mtools dosfstools）" >&2; exit 1; }
done

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
TREE="$WORK/tree"
mkdir -p "$TREE/EFI/BOOT" "$TREE/boot"

# GRUB 的模块目录（grub-efi-arm64-bin 装到这里；可用 GRUB_LIB 环境变量覆盖，
# 例如 CI 上把 Debian 的包解到别处时）
GRUB_LIB="${GRUB_LIB:-/usr/lib/grub/arm64-efi}"
[ -d "$GRUB_LIB" ] || { echo "::error::找不到 $GRUB_LIB（需要 grub-efi-arm64-bin）" >&2; exit 1; }

# 1) standalone GRUB：把配置和它用到的模块全部嵌进去
grub-mkstandalone \
  --format=arm64-efi \
  --directory="$GRUB_LIB" \
  --output="$TREE/EFI/BOOT/BOOTAA64.EFI" \
  --modules="part_gpt part_msdos fat ext2 normal linux fdt echo configfile ls search search_label search_fs_uuid test sleep reboot halt" \
  "boot/grub/grub.cfg=$GRUB_CFG"

# 2) 外面再放一份可读的配置（内容同上，内核命令行按参数填）
sed "s|^linux .*|linux /boot/vmlinuz ${CMDLINE}|" "$GRUB_CFG" > "$TREE/EFI/BOOT/grub.cfg" 2>/dev/null || cp "$GRUB_CFG" "$TREE/EFI/BOOT/grub.cfg"

# 3) 设备树与内核
cp "$DTB" "$TREE/boot/v168.dtb"
cp "$KERNEL" "$TREE/boot/vmlinuz"

# 4) 做成 FAT32 镜像
mkdir -p "$(dirname "$OUT")"
rm -f "$OUT"
dd if=/dev/zero of="$OUT" bs=1M count="$SIZE_MIB" status=none
mkfs.fat -F 32 -n ESP "$OUT" >/dev/null
# mcopy 的规则：源是目录时必须加 -s 才递归；目标写成 ::/NAME 时，源目录会变成 ::/NAME/<源目录名>，
# 所以这里复制的是目录 *里面的内容*（"$TREE/EFI/"），目标才是想要的 ::/EFI。
# 第一版没加 -s，EFI/BOOT 整个没进镜像；CI 当时还报了成功——所以下面加了自检。
mcopy -s -i "$OUT" "$TREE/EFI/" ::/EFI
mcopy -s -i "$OUT" "$TREE/boot/" ::/boot

# 自检：UEFI 固定从 \EFI\BOOT\BOOTAA64.EFI 启动，这个文件必须在镜像里；用 mdir 核对
echo "--- mdir ::/EFI/BOOT ---"; mdir -i "$OUT" ::/EFI/BOOT
echo "--- mdir ::/boot ---";      mdir -i "$OUT" ::/boot
mdir -i "$OUT" ::/EFI/BOOT | grep -qi "BOOTAA64.EFI" || { echo "::error::镜像里没有 ::/EFI/BOOT/BOOTAA64.EFI" >&2; exit 1; }
mdir -i "$OUT" ::/boot | grep -qi "vmlinuz" || { echo "::error::镜像里没有 ::/boot/vmlinuz" >&2; exit 1; }
mdir -i "$OUT" ::/boot | grep -qiE "v168[ ~0-9]*[-~]?[[:space:]]+dtb" || { echo "::error::镜像里没有 ::/boot/v168.dtb" >&2; exit 1; }
echo "ESP 镜像：$OUT（$(stat -c %s "$OUT") 字节）"
echo "  EFI/BOOT/BOOTAA64.EFI  $(stat -c %s "$TREE/EFI/BOOT/BOOTAA64.EFI") 字节（GRUB standalone）"
echo "  boot/v168.dtb          $(stat -c %s "$DTB") 字节"
echo "  boot/vmlinuz           $(stat -c %s "$KERNEL") 字节（$(basename "$KERNEL")）"
