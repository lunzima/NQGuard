# NQGuard

NQGuard 是面向 Windows 的 AMD 独显功耗与核心频率守护工具。仓库包含后台服务、OSD 客户端和 `navi33adj` 命令行工具。后台服务按档位设置 RX 7600M XT 的 SMU GFXCLK 软上限和 PPT；用户按全局热键循环切档，并在屏幕中下方显示半透明 OSD。

它不追求把显卡推到极限，而是让显卡按稳定、可重复的功耗与频率状态工作。本工具只管理独立 GPU 的 GFXCLK 软限与 PPT，不管理 CPU 频率、功耗或散热策略，也不以 CPU 型号作为适用条件。

![NQGuard 平衡模式 OSD](assets/screenshots/balanced.png)

其他状态样张：[安静](assets/screenshots/quiet.png)、[平衡](assets/screenshots/balanced.png)、[性能](assets/screenshots/performance.png)、[离线](assets/screenshots/offline.png)。样张使用 `alt` 名称；离线样张由 `--preview ... 0` 生成，只展示离线配色与无连接状态，不含实际离线时的标题和详情。

## 名称

程序和服务标识使用 `NQGuard`。界面显示名由 `[ui] name` 选择：

| 值 | 中文显示 | 英文显示 |
| --- | --- | --- |
| `amd` | AMD 显卡调频 | AMD GPU TUNING |
| `alt` | 农企显卡调频 | AGRI-ENTERPRISE GPU TUNING |
| `plain` | 显卡功耗调频 | GPU POWER MODE |

默认值为 `amd`。`alt` 是备选名称，英文资源直接写 `AGRI-ENTERPRISE`；`plain` 不使用厂商商标。

“农企”是中文硬件社区对 AMD 的旧俗称。AMD 在推土机、打桩机、压路机、挖掘机等架构时期的产品代号带有工程机械意象，因此产生了这个称呼。

## 支持硬件

服务仅接受设备 ID `1002:7480`（Radeon RX 7600M XT）。`navi33adj` 优先选择 `1002:7480`，未找到时会回退识别同家族的 `1002:7481`–`7499`。

## 守护内容

- 服务通过 `inpoutx64` 的 `MapPhysToLin` 映射 GPU BAR5 的 SMU 页，通过 WinRing0x64 驱动的 PCI 配置读取 IOCTL 定位设备与 BAR5。两个旧内核组件是已知限制，仅建议在无强反作弊的受控机器上使用。
- 服务或 `navi33adj` 打开 GPU 时若 `inpoutx64` 服务缺失，会自动尝试安装并启动该驱动；只有由 NQGuard 首次安装的驱动会记录归属标记。
- GFXCLK 每 5 秒重新下发软下限与软上限；软限没有公开回读，外部复位后由下一轮重新施加。
- PPT 每 60 秒回读；偏离当前档位目标时重写，并连续三次回读匹配才计为生效。
- 某项失败时只推迟该项的下一轮，从基础间隔按连续失败次数翻倍，单次上限 60 秒；成功后恢复原节拍。手动切档与系统恢复事件会清零退避并立即应用。
- 服务正常停止时恢复 GFXCLK soft min/max 为 auto、PPT 为 80 W。

| 档位 | 英文名 | 中文名 | GFX 软上限 | PPT |
| --- | --- | --- | --- | --- |
| 1 | QUIET | 安静 | 1720 MHz | 70 W |
| 2 | BALANCED | 平衡 | 1940 MHz | 80 W |
| 3 | PERFORMANCE | 性能 | 2200 MHz | 100 W |

默认档位为 BALANCED，软下限为 auto；循环顺序为 1 → 2 → 3 → 1。

## OSD 与热键

- 默认全局热键为 `Alt+Shift+Q`，可通过 `[ui] hotkey=` 修改；按住不放只响应首次按下，松开后才可再次触发，300 ms 内的重复按键被忽略。
- OSD 位于鼠标所在工作区的中下方，按工作区尺寸缩放，优先使用 Per-Monitor V2 DPI 感知。
- 卡片为逐像素 alpha 的浅灰圆角窗口，阴影按圆角矩形距离场衰减；文字使用系统消息字体，图标为白色线条，源文件为 SVG，运行时加载 RGBA PNG。
- 启动或切档成功时显示档位；连接失败显示离线，等待超时显示繁忙，回复无效显示服务异常，热键注册失败显示热键被占用提示。正常界面仅时钟与功耗检查均通过时显示「生效」，否则显示「检查」。
- 界面文字来自外置 UTF-8 资源 `assets/lang/<code>.ini`，当前附带 `en.ini` 与 `zh-CN.ini`；缺失条目回退到英文。`[ui] language=` 可填 `auto` 或目录中存在的语言代码；`auto` 按 Windows UI locale 的完整标签、主语言标签依次匹配，未命中时回退英文，其他中文变体使用 `zh-CN`。新增语言时加入 `<code>.ini`，条目键参照 `en.ini`；可选 `_meta.typography=cjk` 启用 CJK 排版参数，缺省为 `default`。`[ui] name=` 可填 `amd`、`alt`、`plain`。
- Agent 与服务通过命名管道通信；服务端拒绝远程客户端，并断开 2 秒内不发送请求的连接。

## 安装与卸载

在仓库根目录构建：

```bash
mingw32-make all
```

然后以管理员身份运行安装脚本：

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install.ps1
```

安装脚本创建 `C:\ProgramData\NQGuard`，设置管理员所有并限制标准用户写入，复制服务、OSD 客户端、命令行工具、图标、语言资源与驱动文件，写入安装标记；若 `NQGuardWinRing0` 服务不存在则安装一次并记录归属标记，注册并启动 LocalSystem 服务 `NQGuard`，设置失败重启，并写入当前用户的 Agent 自启动项。可选 `-EnableLog` 打开文件日志。安装只结束安装目录路径下的 Agent 进程。

卸载：

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install.ps1 -Uninstall
```

卸载先验证安装目录的所有者、重解析点、安装标记和可执行文件，再恢复显卡默认限额、删除服务、自启动项、程序文件、语言资源和安装标记，保留配置与日志。只有带 NQGuard 归属标记且服务镜像路径仍匹配的 `inpoutx64` 和 `NQGuardWinRing0` 驱动服务才会被移除，未由本安装器创建的服务不会被移除。缺少安装标记的旧安装须先用当前脚本重新安装，再执行卸载。

## 配置

配置位于 `C:\ProgramData\NQGuard\NQGuard.ini`，服务热加载；无效修改记日志并沿用上一份有效配置。`[ui]` 由 OSD 客户端在启动时读取，修改后重启 Agent。安装时生成的默认内容：

```ini
[guard]
start_mode=2
gfx_min_mhz=auto

[mode1]
name=QUIET
gfx_max_mhz=1720
ppt_limit_mw=70000

[mode2]
name=BALANCED
gfx_max_mhz=1940
ppt_limit_mw=80000

[mode3]
name=PERFORMANCE
gfx_max_mhz=2200
ppt_limit_mw=100000

[log]
enabled=0

[ui]
language=auto
name=amd
hotkey=Alt+Shift+Q
```

- `[guard]`：`start_mode` 为 1–3；`gfx_min_mhz` 为 `auto` 或正整数，须落在硬件 DPM 范围内且不高于每档 `gfx_max_mhz`。
- `[mode1]`–`[mode3]`：档名须为 1–12 位 `[A-Za-z0-9_-]` 且互不相同；`gfx_max_mhz` 须在硬件 DPM 范围内；`ppt_limit_mw` 须为 60000–120000 且是 1000 的整数倍。
- `[log]`：`enabled=0` 默认关闭服务端文件日志；设为 `1` 后写入 `C:\ProgramData\NQGuard\NQGuard.log`，超过 2 MB 轮转，改名失败时暂停写入超限文件。Agent 日志单独写入 `%LOCALAPPDATA%\NQGuard\agent.log`，追加且不轮转。
- `[ui]`：`language` 接受 `auto` 或 1–31 位 ASCII 字母、数字、连字符组成，首尾不为连字符，且资源文件存在的语言代码；无效或缺失时回退自动选择并写入 Agent 日志。`name` 仅接受 `amd`、`alt`、`plain`，非法值回退默认并写入日志。该节只影响 OSD 客户端。
- `[ui] hotkey`：至少包含一个修饰键 `Ctrl`、`Shift`、`Alt`、`Win`，以及一个按键 `A-Z`、`0-9`、`F1`-`F11`、`F13`-`F24` 或 `Space`、`Tab`、`Enter`、`Backspace`、`Esc`、`Insert`、`Delete`、`Home`、`End`、`PageUp`、`PageDown`、`Up`、`Down`、`Left`、`Right`、`Pause`、`PrintScreen`。用 `+` 连接，大小写不敏感；非法值回退默认热键并写入 Agent 日志，修改后需重启 Agent。
- 配置文件支持 UTF-16 LE 与 UTF-8，需管理员编辑。`[guard]`、`[mode]`、`[log]` 缺少必需键、重复键、越界或格式错误时，整份配置视为无效。

## 运行模式

```text
NQGuard.exe --once       应用一次并打印状态
NQGuard.exe --console    前台运行守护循环
NQGuard.exe --restore    恢复 GFX soft limits=auto、PPT=80 W
NQGuard.exe              作为 Windows 服务运行
```

服务控制：`sc.exe stop NQGuard`、`sc.exe start NQGuard`、`sc.exe query NQGuard`。

OSD 客户端支持生成预览图：`NQGuardAgent.exe --preview <输出.png> [0|1|2|3]`，其中 `0` 为离线配色，`1` 为安静，`2` 为平衡，`3` 为性能；省略模式时为 `2`，其他参数返回退出码 2。

## 命令行工具

`navi33adj.exe` 用于手动查看和设置 SMU 状态，需要管理员权限，与服务共用底层 GPU/SMU 实现：

```text
navi33adj.exe --info                显示设备、SMU 版本与当前 PPT
navi33adj.exe --freq-info           显示 DPM 频率范围与档位
navi33adj.exe --ppt-limit=80000     设置 PPT，单位 mW，步进 1 W
navi33adj.exe --gfx-min=auto        恢复 GFXCLK 软下限
navi33adj.exe --gfx-max=1940        设置 GFXCLK 软上限，单位 MHz
navi33adj.exe --install-driver      安装并启动 InpOut
navi33adj.exe --uninstall-driver    仅移除 NQGuard 创建且路径仍匹配的 InpOut
```

限额是易失设置，重启或驱动电源状态变化后可能恢复。高于 100 W 的 PPT 只在 VBIOS 与散热条件允许时短时使用。

`--uninstall-driver` 不会改动其他软件预装的共享 InpOut：只有存在归属标记且服务镜像路径仍为 `System32\Drivers\inpoutx64.sys` 时才停止并删除驱动。

## 代码结构

- `core/`：服务与命令行工具共用的 GPU 定位、SMU 邮箱、D3D11 唤醒代码。每次打开 GPU 时先唤醒设备并等待 PCI 内存解码恢复，再读取 BAR5 与访问 SMU。
- `src/service.c`：服务生命周期、配置重载、守护调度、管道服务与模式切换。
- `src/config.c`、`src/config.h`：配置模型、默认值、解析与范围校验。
- `src/agent.cpp`：分层窗口 OSD、全局热键与命名管道客户端。
- `src/lang.cpp`、`src/lang.h`：UTF-8 语言资源加载、locale 匹配、排版参数与英文回退。
- `src/log.c`、`src/log.h`：控制台、文件日志与轮转。
- `tools/navi33adj/src/main.c`：独立命令行入口。
- `assets/lang/`：随附英文与简体中文界面资源，支持继续添加同格式语言包。
- `scripts/install.ps1`：安装、卸载与 ACL 设置。

## 构建

需要 MinGW-w64 的 gcc、g++、ar 与 mingw32-make。产物在 `build/`：`NQGuard.exe`、`NQGuardAgent.exe`、`navi33adj.exe`、`libnqguard_core.a`、`inpoutx64.dll`、`WinRing0x64.sys`、图标与语言资源。

## 已知限制

- 服务只支持 `1002:7480`；`navi33adj` 的通用设备回退不表示其他型号已做功能验证。
- InpOut/WinRing0 为旧内核组件，具有已知安全风险。
- SMU 参数没有公开文档；驱动或 VBIOS 变化可能改变行为，限额均为易失设置。
- 不提供 TDC/EDC 写入，也不建立实时功耗、电流、温度遥测。

## 许愿

- 盼望 [PawnIO.Modules PR #153](https://github.com/namazso/PawnIO.Modules/pull/153) 合入；合入后将使用 PawnIO 取代 InpOut/WinRing0 旧驱动。
- 欢迎外部贡献者提交 issue、改进和 pull request。

## 许可证与商标

本项目采用 LGPL-3.0-or-later，详见 [LICENSE](LICENSE)。

文中提及的 AMD、Radeon、Windows 等名称与商标归各自权利人所有，本项目与上述厂商无关。
