@echo off
chcp 65001 >nul
setlocal
net session >nul 2>&1
if errorlevel 1 (
    echo [提示] 需要管理员权限来注册系统 TSF 输入法中间层，正在请求提权...
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)

set "SRC=%~dp0build"
set "DST=%ProgramFiles%\MspyNoInline"

if not exist "%SRC%\MspyNoInline_x64.dll" (
    echo [错误] 未找到编译产物，请先运行 build.bat
    pause
    exit /b 1
)

taskkill /F /IM MspyNoInlineTray.exe >nul 2>&1
if not exist "%DST%" mkdir "%DST%"

rem 清理之前遗留的旧版本备份文件（若已不再被占用）
del /Q "%DST%\*_old_*.dll" >nul 2>&1

rem 若 DLL 正在被已打开的软件占用，先重命名再复制新版本
for %%A in (x64 x86) do (
    if exist "%DST%\MspyNoInline_%%A.dll" (
        move /Y "%DST%\MspyNoInline_%%A.dll" "%DST%\MspyNoInline_%%A_old_%RANDOM%.dll" >nul 2>&1
    )
    copy /Y "%SRC%\MspyNoInline_%%A.dll" "%DST%\MspyNoInline_%%A.dll" >nul
)
copy /Y "%SRC%\MspyNoInlineTray.exe" "%DST%\MspyNoInlineTray.exe" >nul
copy /Y "%~dp0uninstall.bat" "%DST%\uninstall.bat" >nul

rem 授予 UWP / AppContainer (新版记事本、Edge 等) 读取与执行权限
icacls "%DST%" /grant "*S-1-15-2-1:(OI)(CI)(RX)" /grant "*S-1-15-2-2:(OI)(CI)(RX)" /T >nul

rem 注册 64 位和 32 位 TSF COM 组件
"%SystemRoot%\System32\regsvr32.exe" /s "%DST%\MspyNoInline_x64.dll"
"%SystemRoot%\SysWOW64\regsvr32.exe" /s "%DST%\MspyNoInline_x86.dll"

rem 初始化用户配置（默认启用，强制原生候选框，关闭调试日志，托盘开机自启）
reg add "HKCU\Software\MspyNoInline" /v Enabled /t REG_DWORD /d 1 /f >nul
reg add "HKCU\Software\MspyNoInline" /v ForceNativeUI /t REG_DWORD /d 1 /f >nul
reg add "HKCU\Software\MspyNoInline" /v DebugLog /t REG_DWORD /d 0 /f >nul
reg add "HKCU\Software\Microsoft\Windows\CurrentVersion\Run" /v MspyNoInlineTray /t REG_SZ /d "\"%DST%\MspyNoInlineTray.exe\"" /f >nul

rem 通过 explorer 启动托盘程序，确保以普通用户权限常驻（方便所有游戏和普通进程跨进程通信）
explorer.exe "%DST%\MspyNoInlineTray.exe"

echo.
echo ========================================================
echo  安装成功！微软拼音非内嵌预编辑已启用。
echo  - 新打开的窗口及大多数已打开的窗口会立即生效。
echo  - 可在任务栏右下角托盘图标中随时暂停/切换主题/调整字号。
echo  - 如需卸载并恢复原版微软拼音，请运行 uninstall.bat。
echo ========================================================
pause
