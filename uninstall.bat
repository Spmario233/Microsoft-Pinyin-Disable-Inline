@echo off
chcp 65001 >nul
setlocal
net session >nul 2>&1
if errorlevel 1 (
    echo [提示] 需要管理员权限来卸载系统 TSF 组件，正在请求提权...
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)

set "DST=%ProgramFiles%\MspyNoInline"

rem 先立即关闭启用开关，让已加载的程序立刻恢复原版微软拼音行为
reg add "HKCU\Software\MspyNoInline" /v Enabled /t REG_DWORD /d 0 /f >nul 2>&1
taskkill /F /IM MspyNoInlineTray.exe >nul 2>&1

if exist "%DST%\MspyNoInline_x64.dll" "%SystemRoot%\System32\regsvr32.exe" /u /s "%DST%\MspyNoInline_x64.dll"
if exist "%DST%\MspyNoInline_x86.dll" "%SystemRoot%\SysWOW64\regsvr32.exe" /u /s "%DST%\MspyNoInline_x86.dll"

reg delete "HKCU\Software\Microsoft\Windows\CurrentVersion\Run" /v MspyNoInlineTray /f >nul 2>&1
reg delete "HKCU\Software\MspyNoInline" /f >nul 2>&1

del /Q "%DST%\*.dll" "%DST%\*.exe" >nul 2>&1

echo.
echo ========================================================
echo  卸载完成！已完全恢复系统原版《微软拼音输入法》。
echo  （部分仍在运行中的程序在下次重启后将彻底释放 DLL 文件）
echo ========================================================
pause
