# V168 的 UEFI（EDK2）引导

给 V168（MediaTek MT6737T + MT6328）提供完整可用的 UEFI 固件：开机进入 UEFI，从 eMMC 或 TF 卡引导 Linux。
内核由 [kernel](https://github.com/kesry-mobile/kernel) 提供，构建流程、移植文档和发布记录在 [v168-ci](https://github.com/kesry-mobile/v168-ci)。

## 当前状态（2027-01-01 更新）

| 项 | 状态 |
| --- | --- |
| 社区调研与选型 | 已完成，见 v168-ci `docs/9-edk2-mt6735-community-research.md` |
| 仓库结构、V168 平台包、32 位入口 shim、CI 工作流 | 已建立；**CI 全绿**（2026-12-23，run 51283709572），产出 `boot-uefi-v168.img` 4.0 MiB |
| 实机进入 UEFI（显示、按键） | **已验证可进入固件并显示日志（2026-12-26 第 122 条，入口 shim→ATF→SEC 与 LK 帧缓冲显示成立）**；按键与 UEFI 菜单/Shell 交互尚未验证 |
| eMMC / TF 卡、USB 主机 | MSDC 驱动已在真机上运行，**卡在 eMMC CMD0 无响应**（第 123–131 条）；最新按主线 `mtk-sd.c` 重写发命令流程，**待上机**；TF 卡/USB 主机未验证 |
| 实时时钟（MT6328） | 驱动已编译进固件，未上过真机 |
| 电池电压 / 充电器状态 / 电量（启动管理器显示一行） | 驱动已编译进固件，未上过真机 |
| UEFI 变量重启后保留 | 变量区放在重启后保留的内存里（`0x43FF0000`），断电或冷启动会丢失；未上过真机 |
| ESP 镜像（GRUB + 设备树 + 内核） | **CI 产出 `esp-v168.img`** 并通过内容自检（2026-12-23），未上过真机 |
| 变量写到 ESP（断电也保留） | 未开始，等 eMMC 驱动真机验证后做 |

验收标准和缺口表见 v168-ci `docs/9-edk2-mt6735-community-research.md` 第 5 节，设计与进度见 `docs/10-edk2-port.md`，安装与回退步骤见 `docs/11-uefi-install.md`。

安装包：v168-ci 的 `edk2` 工作流每次成功都会产出 `v168-uefi-release`——两个镜像、安装文档、设计文档和校验和打成一个 zip，由 v168-ci 的 `tools/mkrelease.py` 生成。

## 基底

以 [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) 为基底，固定在 `UPSTREAM.toml` 记录的提交上。
本仓库**不复制上游源码**，只放 V168 自己的部分，构建时再与上游合并：

```
UPSTREAM.toml          上游仓库与固定提交；允许 overlay 覆盖的上游文件名单
overlay/               叠到上游树上的文件，目录结构与上游一致
  Platforms/V168/v168Pkg/      平台包：DSC/FDF、构建脚本、内存表、按键、调试输出、LK 帧缓冲的显示驱动
  Resources/Configs/v168.toml  上游 build_uefi.py 读取的固件卷基址与大小
shim/                  32 位入口 shim（V168BootShim.S）：原厂 LK 按 32 位跳进来，由它交给 ATF 切到 AArch64
tools/prepare.py       取出上游、初始化子模块、叠上 overlay（CI 和构建机用）
tools/bootimg.py       把 shim 和固件卷打成 boot-uefi-v168.img，并自检
patches/               对上游文件的补丁（目前为空）
```

改动规则：

- 新功能写在 `overlay/` 里 V168 自己的目录下；要改上游文件时先想能不能在自己的包里解决，确实不行再登记到 `UPSTREAM.toml` 的 `[overlay].override`（`prepare.py` 对未登记的覆盖会报错）。
- 从上游复制或改写的文件保留原文件头的版权和许可声明。上游代码是 BSD-2-Clause-Patent，本仓库自有代码的许可见 `LICENSE`。

## 启动链

```
preloader → 原厂 LK（不改）→ 0x40200000：入口 shim（AArch32）
              → smc 0x82000200 → ATF 切到 AArch64 → 0x40201000：EDK2 SEC → DXE → 启动管理器
              → ESP 上的引导程序加载 v168.dtb 与主线内核
```

V168 与社区机型的差别：原厂 LK 不切换到 64 位，而是按 32 位协议跳到 boot.img 的 `kernel_addr`，所以内核段第一页是 32 位 shim，固件卷紧随其后，不搬运。三处常量必须一致，`tools/bootimg.py` 在打包时核对：

| 常量 | 值 | 出现在 |
| --- | --- | --- |
| `kernel_addr` | `0x40200000` | `tools/bootimg.py` |
| 固件卷入口 | `0x40201000` | `shim/V168BootShim.S`、`overlay/Resources/Configs/v168.toml`、`v168Pkg/Library/MemoryMapLib` |
| 帧缓冲 | `0xBF330000`，720×1280，行距 2944 字节 | `v168.dsc`、`v168Pkg/Library/MemoryMapLib`、`V168SerialPortLib`、`LkFrameBufferDxe` |

## 构建

构建只在 CI 或构建机上进行（项目规则：不在本地编译）。

- CI：v168-ci 的 `edk2` 工作流（`.github/workflows/edk2.yml`），手动触发或随 v168-ci 的 `main` 推送该工作流时运行，产物在 artifact `v168-uefi`。
- 构建机上的步骤与 CI 相同：

```bash
python3 tools/prepare.py --work work        # 上游 + 子模块 + overlay → work/Mu-Silicium
export CLANGPDB_AARCH64_PREFIX=aarch64-linux-gnu-
python3 -m pip install -r work/Mu-Silicium/pip-requirements.txt
cd work/Mu-Silicium && python3 build_uefi.py -d v168 -r DEBUG
make -C shim
python3 tools/bootimg.py pack --shim shim/V168BootShim.bin \
  --fd work/Mu-Silicium/Build/v168Pkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd --out out/boot-uefi-v168.img
python3 tools/bootimg.py check --image out/boot-uefi-v168.img --outdir out
```

依赖与上游 `setup_env.sh -p apt` 相同：clang、llvm、lld、gcc-aarch64-linux-gnu、python3 与 `pip-requirements.txt` 里的包。

## 调试与回退

- DEBUG 构建把日志同时写到屏幕（LK 的帧缓冲）和 Linux ramoops 的控制台区。设备重启进 Linux 后读 `/sys/fs/pstore/console-ramoops-0`（systemd 会把它搬到 `/var/lib/systemd/pstore/`），就能看到这次 UEFI 运行到哪里。
- 上机验证先用 `fastboot boot boot-uefi-v168.img`（只在内存里启动，不动 boot 分区）。确认可用后再刷入 boot 分区。
- 刷入后如果 UEFI 起不来，用按键组合回到原厂 LK 的 fastboot，`fastboot boot boot-linux-v168.img` 或刷回直启 Linux 的 boot 分区即可，不需要拆机。

## 约束

- 不提交编译产物（`work/`、`out/`、`Build/`、`Conf/`、`*.fd`、`*.efi`、shim 的 `.o/.bin`），由 `.gitignore` 排除。
- 不提交凭据。
- 不在本地编译，也不在本地跑 qemu；验证走 CI 与实机。
- 上游版本只通过 `UPSTREAM.toml` 更换，更换后重新做实机验收。
