# edk2

V168 的 edk2（UEFI）引导仓库。

## 职责

- 提供 UEFI 引导链：初始化平台、找到并启动内核/系统。
- 只负责引导相关内容；内核由 [kernel](https://github.com/kesry-mobile/kernel) 提供，构建流程与文档在 [v168-ci](https://github.com/kesry-mobile/v168-ci)。

## 当前状态：暂缓

第一阶段（P1）的启动链不涉及本项目。等 `kernel` 第一版**带 USB 的内核成功启动**后，再启动 edk2 相关开发（阶段划分见 v168-ci 的阶段规划）。

## 约束

- 不提交编译产物（`Build/`、`Conf/`、`*.efi`、`*.fd` 等），由 `.gitignore` 排除。
- 不提交凭据。
