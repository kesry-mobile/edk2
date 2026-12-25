#!/usr/bin/env python3
"""V168 UEFI 的 boot.img 打包与自检（只用标准库）。

镜像结构（Android boot image v0，页大小 2048，与原厂 boot.img 同一布局）：

    kernel 段 = [入口 shim，4096 字节] + [EDK2 固件卷 SILICIUM_UEFI.fd]
                 ^ LK 加载到 0x40200000 并按 32 位跳入
                                    ^ 固件卷入口 0x40201000（不搬运）

原厂 LK 不解析内核头、也不校验 id，所以内核段是未压缩的原始数据。

用法：
    tools/bootimg.py pack  --shim shim/V168BootShim.bin --fd <SILICIUM_UEFI.fd> --out boot-uefi-v168.img [--name ...]
    tools/bootimg.py check --image boot-uefi-v168.img [--outdir DIR]
    tools/bootimg.py info  --image boot-uefi-v168.img

check 会核对：shim 的两个入口字、固件卷头（_FVH）、配置里的基址与大小三处一致、
镜像不超过 boot 分区的 16 MiB，并写出 SHA256SUMS 和 build-info.txt。
"""

import argparse
import hashlib
import json
import struct
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

MAGIC = b"ANDROID!"
FV_SIGNATURE = b"_FVH"
FDT_MAGIC = b"\xd0\x0d\xfe\xed"
FV_SIGNATURE_OFFSET = 0x28
HDR_FMT_V0 = "<8s10I16s512s32s1024s"

# 与 shim/V168BootShim.S、overlay/Platforms/V168/v168Pkg 的内存表保持一致
KERNEL_ADDR = 0x40200000
SHIM_SIZE = 0x1000
SHIM_ENTRY_A32 = 0xEA000012
SHIM_ENTRY_A64 = 0x14000004

# 原厂 LK 按 ARM zImage 的格式解析内核段：从镜像偏移 0x28 和 0x2c 各读一个 32 位数，
# 两者之差就是「内核」的长度，设备树必须紧跟在它后面，而且开头是 FDT 魔数。找不到设备树时
# LK 打印 "Can't find device tree" 然后停住，直到复位——根本不会跳到入口程序。
# 入口 shim 没有占用这两个位置，所以由本工具填写：0x28 = 0（内核从偏移 0 开始），
# 0x2c = 设备树相对镜像的偏移。设备树追加在固件卷之后。
ZIMAGE_FIELD_START = 0x28
ZIMAGE_FIELD_END = 0x2C

# 与原厂 boot.img 相同的其余字段（见 v168-ci/artifacts/boot/header.json）
RAMDISK_ADDR = 0x44000000
SECOND_ADDR = 0x40F00000
TAGS_ADDR = 0x4E000000
PAGE_SIZE = 2048
CMDLINE = "bootopt=64S3,32N2,64N2"
BOOT_PARTITION_SIZE = 16 * 1024 * 1024


def align(size: int, page: int) -> int:
    return (size + page - 1) // page * page


def load_fd_config() -> tuple[int, int]:
    """固件卷的基址和大小来自平台配置（build_uefi.py 也读它）。"""
    with open(ROOT / "overlay" / "Resources" / "Configs" / "v168.toml", "rb") as handle:
        config = tomllib.load(handle)["uefi_fd"]

    def number(value):
        return int(value, 0) if isinstance(value, str) else int(value)

    return number(config["base"]), number(config["size"])


def pack(shim: Path, fd: Path, dtb: Path, out: Path, name: str) -> dict:
    fd_base, fd_size = load_fd_config()
    shim_data = shim.read_bytes()
    fd_data = fd.read_bytes()
    dtb_data = dtb.read_bytes()

    if len(shim_data) != SHIM_SIZE:
        raise SystemExit(f"shim 大小是 {len(shim_data)}，应为 {SHIM_SIZE}")
    if fd_base != KERNEL_ADDR + SHIM_SIZE:
        raise SystemExit(f"uefi_fd.base=0x{fd_base:x} 与 kernel_addr+shim=0x{KERNEL_ADDR + SHIM_SIZE:x} 不一致")
    if len(fd_data) != fd_size:
        raise SystemExit(f"固件卷大小是 {len(fd_data)}，配置里是 {fd_size}")
    if not dtb_data.startswith(FDT_MAGIC):
        raise SystemExit(f"{dtb} 不是设备树（开头没有 FDT 魔数）")
    if len(shim_data) < ZIMAGE_FIELD_END + 4:
        raise SystemExit("入口 shim 太短，放不下 zImage 头部字段")

    kernel = shim_data + fd_data
    # 填 LK 要读的两个字段。入口 shim 的 0x28/0x2c 本来是 0，这里改写后入口指令不受影响。
    kernel = (
        kernel[:ZIMAGE_FIELD_START]
        + struct.pack("<II", 0, len(kernel))
        + kernel[ZIMAGE_FIELD_END + 4:]
    )
    kernel += dtb_data
    kernel_id = hashlib.sha1(struct.pack("<I", len(kernel)) + kernel + struct.pack("<I", 0)).digest()
    image_id = kernel_id.ljust(32, b"\0")

    header = struct.pack(
        HDR_FMT_V0,
        MAGIC,
        len(kernel), KERNEL_ADDR,
        0, RAMDISK_ADDR,
        0, SECOND_ADDR,
        TAGS_ADDR, PAGE_SIZE, 0,
        0, name.encode()[:15].ljust(16, b"\0"),
        CMDLINE.encode().ljust(512, b"\0"), image_id, bytes(1024),
    )

    image = header.ljust(PAGE_SIZE, b"\0") + kernel.ljust(align(len(kernel), PAGE_SIZE), b"\0")
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(image)

    return {"image": str(out), "size": len(image), "kernel_size": len(kernel),
            "dtb_offset": len(shim_data) + len(fd_data), "dtb_size": len(dtb_data),
            "kernel_addr": f"0x{KERNEL_ADDR:08x}", "fd_base": f"0x{fd_base:x}", "fd_size": fd_size,
            "cmdline": CMDLINE}


def parse(image_path: Path) -> dict:
    data = image_path.read_bytes()
    if data[:8] != MAGIC:
        raise SystemExit(f"{image_path} 不是 Android boot image")
    fields = struct.unpack_from(HDR_FMT_V0, data, 0)
    (magic, kernel_size, kernel_addr, ramdisk_size, ramdisk_addr, second_size, second_addr,
     tags_addr, page_size, header_version, os_version, name, cmdline, image_id, extra) = fields
    kernel = data[page_size:page_size + kernel_size]
    return {
        "size": len(data), "page_size": page_size, "header_version": header_version,
        "kernel_size": kernel_size, "kernel_addr": f"0x{kernel_addr:08x}",
        "ramdisk_size": ramdisk_size, "tags_addr": f"0x{tags_addr:08x}",
        "cmdline": cmdline.split(b"\0")[0].decode("ascii", "replace"),
        "name": name.split(b"\0")[0].decode("ascii", "replace"),
        "sha256": hashlib.sha256(data).hexdigest(),
        "kernel": kernel,
    }


def check(image_path: Path, outdir: Path | None) -> dict:
    info = parse(image_path)
    kernel = info["kernel"]
    fd_base, fd_size = load_fd_config()
    problems = []

    def expect(condition: bool, message: str) -> None:
        if not condition:
            problems.append(message)

    expect(info["page_size"] == PAGE_SIZE, f"page_size={info['page_size']}")
    expect(info["header_version"] == 0, f"header_version={info['header_version']}")
    expect(info["kernel_addr"] == f"0x{KERNEL_ADDR:08x}", f"kernel_addr={info['kernel_addr']}")
    expect(info["ramdisk_size"] == 0, f"ramdisk_size={info['ramdisk_size']}")
    expect(info["cmdline"] == CMDLINE, f"cmdline={info['cmdline']!r}")
    expect(len(kernel) > SHIM_SIZE + fd_size, f"kernel 段 {len(kernel)} 字节，应大于 shim {SHIM_SIZE} + 固件卷 {fd_size}（后面还有设备树）")
    expect(info["size"] <= BOOT_PARTITION_SIZE, f"镜像 {info['size']} 字节，超过 boot 分区的 {BOOT_PARTITION_SIZE}")

    if len(kernel) >= SHIM_SIZE + FV_SIGNATURE_OFFSET + 4:
        entry_a32, entry_a64 = struct.unpack_from("<II", kernel, 0)
        expect(entry_a32 == SHIM_ENTRY_A32, f"shim 入口字 0x{entry_a32:08x}（应为 0x{SHIM_ENTRY_A32:08x}）")
        expect(entry_a64 == SHIM_ENTRY_A64, f"shim 第二字 0x{entry_a64:08x}（应为 0x{SHIM_ENTRY_A64:08x}）")
        signature = kernel[SHIM_SIZE + FV_SIGNATURE_OFFSET:SHIM_SIZE + FV_SIGNATURE_OFFSET + 4]
        expect(signature == FV_SIGNATURE, f"固件卷偏移 0x{FV_SIGNATURE_OFFSET:x} 处是 {signature!r}，应为 {FV_SIGNATURE!r}")
# 按原厂 LK 的算法（mt_boot.c 的 32 位内核路径）找设备树：它必须正好落在我们追加的位置上，
# 否则 LK 会停在 "Can't find device tree"，永远跳不到入口程序。
        zimage_start, zimage_end = struct.unpack_from("<II", kernel, ZIMAGE_FIELD_START)
        dtb_offset = zimage_end - zimage_start
        expect(dtb_offset == SHIM_SIZE + fd_size, f"LK 算出的设备树偏移 {dtb_offset}，应为固件卷结束处 {SHIM_SIZE + fd_size}（字段 0x28={zimage_start}, 0x2c={zimage_end}）")
        expect(dtb_offset + 4 <= len(kernel), f"设备树偏移 {dtb_offset} 超出 kernel 段 {len(kernel)}")
        if dtb_offset + 4 <= len(kernel):
            expect(kernel[dtb_offset:dtb_offset + 4] == FDT_MAGIC, f"设备树偏移 {dtb_offset} 处不是 FDT 魔数")
            dtb_total = struct.unpack_from(">I", kernel, dtb_offset + 4)[0]
            expect(dtb_offset + dtb_total <= len(kernel), f"设备树声明 {dtb_total} 字节，超出了 kernel 段")
            info["dtb_offset"] = dtb_offset
            info["dtb_size"] = dtb_total
    else:
        problems.append("kernel 段太短，放不下 shim 和固件卷头")

    for problem in problems:
        print(f"::error::boot.img 自检失败：{problem}")
    if problems:
        raise SystemExit(1)

    info.pop("kernel")
    info.update({"fd_base": f"0x{fd_base:x}", "fd_size": fd_size, "shim_size": SHIM_SIZE})

    if outdir is not None:
        outdir.mkdir(parents=True, exist_ok=True)
        (outdir / "SHA256SUMS").write_text(f"{info['sha256']}  {image_path.name}\n")
        (outdir / "boot-info.json").write_text(json.dumps(info, indent=2, ensure_ascii=False) + "\n")
    return info


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)

    packer = commands.add_parser("pack", help="shim + 固件卷 + 设备树 → boot.img")
    packer.add_argument("--shim", required=True, type=Path)
    packer.add_argument("--fd", required=True, type=Path, help="SILICIUM_UEFI.fd")
    packer.add_argument("--dtb", required=True, type=Path, help="追加在固件卷后的设备树（LK 要求有）")
    packer.add_argument("--out", required=True, type=Path)
    packer.add_argument("--name", default="V168 UEFI")

    checker = commands.add_parser("check", help="自检并写出 SHA256SUMS / boot-info.json")
    checker.add_argument("--image", required=True, type=Path)
    checker.add_argument("--outdir", type=Path)

    inform = commands.add_parser("info", help="打印镜像头信息")
    inform.add_argument("--image", required=True, type=Path)

    args = parser.parse_args()
    if args.command == "pack":
        result = pack(args.shim, args.fd, args.dtb, args.out, args.name)
    elif args.command == "check":
        result = check(args.image, args.outdir)
    else:
        result = parse(args.image)
        result.pop("kernel")
    print(json.dumps(result, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
