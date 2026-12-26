# Win32 运行时文件

以下文件取自 FlyGoat/RyzenAdj 仓库的 `win32/` 目录：

- `inpoutx64.dll`：InpOut 用户态物理内存映射库，加载时启动 `inpoutx64` 内核服务。
- `WinRing0x64.sys`：OpenLibSys/WinRing0 驱动；NQGuard 直接调用其 PCI 配置读取 IOCTL。
- 文件分发遵循上游仓库许可证，主项目 `LICENSE` 为随 RyzenAdj 仓库提供的 LGPL-3.0 文本。

两种旧内核组件都有已知安全风险，仅在本机接受风险、无强反作弊游戏的环境中使用。当前用户态接口需要两者配合：InpOut 负责映射物理内存，WinRing0 驱动负责读取 PCI 配置；单用 InpOut 的端口 I/O 在本机读不到 GPU 配置。

SHA-256：

```text
11bd2c9f9e2397c9a16e0990e4ed2cf0679498fe0fd418a3dfdac60b5c160ee5  WinRing0x64.sys
5f27ed4d5cd58a1ee23deeb802e09e73f3a1d884ce2135f6e827f67b171269e7  inpoutx64.dll
```

上游来源：https://github.com/FlyGoat/RyzenAdj/tree/master/win32
