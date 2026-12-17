# Microsoft Pinyin Disable Inline (MspyNoInline)

通过标准 Windows **TSF (Text Services Framework)** 辅助文本服务，为系统自带的《微软拼音输入法》增加“影子预编辑上下文 + 跨进程独立悬浮预编辑条”，使其在中文模式下像主流国产输入法一样：**在用户确认选词前，不向目标输入框写入任何预编辑拼音字母**。

## 核心特性

- **无内嵌预编辑**：中文模式下拼音预编辑串仅展示在独立悬浮条中，按空格/数字键/回车/鼠标点选确认后，才将最终汉字一次性提交到目标文本框；按 `Esc` 或退格清空时，目标文本框全程无残留。
- **100% 保留原生微软拼音内核**：不修改任何 Windows 系统文件，完整保留云候选、自学习词库、双拼/模糊音、标点符号、中英文 `Shift` 切换、多段分步选词与原生候选框。
- **仅在微软拼音中文模式 + 可编辑区域生效**：英文模式、密码框、只读区域及其他输入法下完全透明不介入，也不会在 `Win+Space` 输入法列表里多出冗余项。
- **屏蔽游戏内接管输入法 UI（可开关）**：
  - 在协议层精准检测显式接管：通过代理应用注册的 `ITfUIElementSink` 识别对候选列表返回 `*pbShow = FALSE` 的 TSF 无界面接管，以及监听 `WM_IME_SETCONTEXT` 识别抹除 `ISC_SHOWUIALLCANDIDATEWINDOW` 的 IMM32 接管；被动监听的桌面应用（Electron/Chromium、Qt 等）保持默认桌面模式，并通过 `IMR_QUERYCHARPOSITION` / `ImmGetCompositionWindow` 精确跟随自绘光标；
  - 仅在确认游戏显式接管时切换至游戏模式，由独立托盘进程通过共享内存 + 纯不透明 GDI 窗口渲染一体化预编辑与候选卡片（避免 `WS_EX_LAYERED` 触发 VRR/G-Sync 锁帧以及游戏渲染线程卡顿）；
  - 自动唤醒 .NET WinForms / XNA 类游戏主循环（防止 `msctf.dll` 吞掉按键消息导致 `Application.Idle` 掉入 `WaitMessage()` 休眠）。
- **系统托盘控制器 + 反作弊兼容模式**：
  - 实时暂停/启用拦截、开关游戏内接管屏蔽、切换浅色/深色/跟随系统主题、调整字号、开机自启与调试日志开关；
  - 内置**“停用系统注册 / 反作弊兼容模式”**开关：游玩带内核反作弊（如 EA Javelin、Riot Vanguard 等校验 DLL 签名的游戏）前可一键注销系统 TSF 注册，避免游戏启动时触发未签名 DLL 拦截弹窗，游玩结束后一键恢复。

## 工作原理

1. 注册 64 位与 32 位 TSF 辅助文本服务（`GUID_TFCAT_TIP_HANDWRITING` + `IMMERSIVESUPPORT` + `UIELEMENTENABLED`），支持桌面程序、32 位游戏及新版记事本/Edge 等 AppContainer 应用。
2. 当检测到当前处于《微软拼音输入法》中文模式且焦点在可编辑文本框时，将 TSF 焦点切换到本模块维护的影子文档（`ITfDocumentMgr` + `ITextStoreACP`），同时真实窗口继续保持 Win32 键盘焦点。
3. 微软拼音的预编辑内容全部写入影子存储，通过共享内存（`Local\MspyNoInlineOverlayShmV1`）推送给独立托盘进程 `MspyNoInlineTray.exe` 展示。
4. 选词确认后，原生 TSF 应用通过直接 EditSession 提交（不中断多段词组），传统 Win32 / CUAS / 游戏窗口通过 `SendInput(KEYEVENTF_UNICODE)`（失败回退 `WM_CHAR`）提交。

## 构建与安装

### 环境要求
- Windows 10 / Windows 11（64 位）
- Microsoft Visual Studio 2019 / 2022 或 Build Tools for Visual Studio（包含 **C++ 桌面开发** x64 / x86 工具链）

### 编译
直接运行项目根目录的构建脚本（会自动通过 `vswhere.exe` 查找本地 Visual Studio 环境）：
```bat
build.bat
```
编译产物位于 `build\` 目录：`MspyNoInline_x64.dll`、`MspyNoInline_x86.dll`、`MspyNoInlineTray.exe`。

### 安装与卸载
- **安装**：右键以管理员身份运行 `install.bat`（或直接双击并在 UAC 提示中确认），将程序安装到 `%ProgramFiles%\MspyNoInline` 并注册 64/32 位 TSF 组件。
- **卸载**：运行 `uninstall.bat` 即可一键反注册并完全恢复系统原版《微软拼音输入法》。

## 注意事项

- 本项目生成的 DLL 为本地编译、无商业代码签名证书。启用带严格内核签名的反作弊游戏前，请先在托盘右键菜单中开启 **“停用系统注册 / 反作弊兼容模式”**（托盘图标变为橙色 `盾`），游戏结束后再次点击即可恢复。

## 项目结构

- `src/dllmain.cpp`：COM 工厂导出与 TSF 注册 / 反注册。
- `src/guids.h`：CLSID / Profile GUID 与注册表常量定义。
- `src/text_service.h` / `src/text_service.cpp`：TSF 焦点与模式监听、影子上下文切换、双通道文本提交、游戏主循环唤醒。
- `src/shadow_store.h` / `src/shadow_store.cpp`：`ITextStoreACP` 与 `ITfContextOwnerCompositionSink` 影子文本存储。
- `src/ui_hijack_guard.h` / `src/ui_hijack_guard.cpp`：TSF 无界面模式拦截与 IMM32 游戏窗口子类化防护。
- `src/overlay_ipc.h`：无锁 Seqlock 共享内存 IPC 协议定义。
- `src/preedit_window.h` / `src/preedit_window.cpp`：TSF 线程消息接收与跨进程悬浮条状态同步（含兜底窗口）。
- `src/tray_overlay.h` / `src/tray_overlay.cpp`：托盘进程内的独立纯不透明双缓冲 GDI 预编辑与候选卡片窗口。
- `src/tray_app.cpp`：系统托盘控制器（实时开关、反作弊停用/恢复注册、主题、字号、开机自启）。
- `src/log.h`：配置读取缓存与可选 UTF-8 调试日志。
- `build.bat` / `install.bat` / `uninstall.bat`：一键编译、安装与卸载脚本。
