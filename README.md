# edk2

V168 的 edk2（UEFI）引导仓库。

## 职责

- 提供 UEFI 引导链：初始化平台、找到并启动内核/系统。
- 只负责引导相关内容；内核由 [kernel](https://github.com/kesry-mobile/kernel) 提供，构建流程与文档在 [v168-ci](https://github.com/kesry-mobile/v168-ci)。

## 当前状态：调研完成，移植启动（2026-12-23）

原计划等 `kernel` 第一版带 USB 的内核成功启动后再开始。2026-12-23 决定立即启动，目标是交付**完整可用**的 UEFI（能从 eMMC 和 TF 卡引导 Linux、USB 主机可用、可回退），不是测试版。

- 社区调研（MT6735 / MT6737 的 EDK2 现状、可复用的代码、缺口、路线）：[v168-ci `docs/9-edk2-mt6735-community-research.md`](https://github.com/kesry-mobile/v168-ci/blob/main/docs/9-edk2-mt6735-community-research.md)
- 调研结论：MT6735 / MT6737 没有完整可用的 EDK2；唯一已有的 MT6735 代码在 [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium)（`MT6735Pkg`，只到 UEFI 界面）；本机原厂 LK 不切换到 64 位，EDK2 必须经 32 位 shim 进入。
- 下一步：确认基底选型后建立源码结构和 CI（构建只在 CI 上进行）。

## 约束

- 不提交编译产物（`Build/`、`Conf/`、`*.efi`、`*.fd` 等），由 `.gitignore` 排除。
- 不在本地编译；构建、打包和校验全部放在 CI（v168-ci 的工作流）里，本地只做源码阅读和镜像打包 / 解包。
- 不提交凭据。
