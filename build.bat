@echo off
chcp 65001 >nul
setlocal
set "ROOT=%~dp0"
set "BUILD=%ROOT%build"
if not exist "%BUILD%" mkdir "%BUILD%"
if not exist "%BUILD%\obj64" mkdir "%BUILD%\obj64"
if not exist "%BUILD%\obj32" mkdir "%BUILD%\obj32"

rem Auto-discover Visual Studio (Community / Professional / Enterprise / BuildTools) via vswhere.exe
set "VSINSTALL="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    for /f "usebackq delims=" %%I in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        if not defined VSINSTALL set "VSINSTALL=%%I"
    )
)
if not defined VSINSTALL (
    for %%Y in (2022 2019) do (
        for %%E in (BuildTools Community Professional Enterprise) do (
            if not defined VSINSTALL if exist "%ProgramFiles%\Microsoft Visual Studio\%%Y\%%E\VC\Auxiliary\Build\vcvars64.bat" set "VSINSTALL=%ProgramFiles%\Microsoft Visual Studio\%%Y\%%E"
            if not defined VSINSTALL if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\%%Y\%%E\VC\Auxiliary\Build\vcvars64.bat" set "VSINSTALL=%ProgramFiles(x86)%\Microsoft Visual Studio\%%Y\%%E"
        )
    )
)
if not defined VSINSTALL (
    echo [错误] 未找到 Visual Studio C++ 编译工具链，请安装 Visual Studio 或 Build Tools（需勾选 C++ 桌面开发组件）。
    exit /b 1
)

set "VCVARS64=%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat"
set "VCVARS32=%VSINSTALL%\VC\Auxiliary\Build\vcvars32.bat"

setlocal
echo === Building x64 DLL ===
call "%VCVARS64%" >nul
cl /nologo /LD /EHsc /utf-8 /std:c++17 /O2 /MT /W3 /DUNICODE /D_UNICODE /DNOMINMAX ^
    "%ROOT%src\dllmain.cpp" ^
    "%ROOT%src\text_service.cpp" ^
    "%ROOT%src\shadow_store.cpp" ^
    "%ROOT%src\preedit_window.cpp" ^
    "%ROOT%src\ui_hijack_guard.cpp" ^
    /Fo"%BUILD%\obj64\\" ^
    /Fe:"%BUILD%\MspyNoInline_x64.dll" ^
    /link /DEF:"%ROOT%src\exports.def" ole32.lib oleaut32.lib user32.lib gdi32.lib advapi32.lib comctl32.lib imm32.lib uuid.lib
if errorlevel 1 exit /b 1

echo === Building Tray Controller (x64) ===
cl /nologo /EHsc /utf-8 /std:c++17 /O2 /MT /W3 /DUNICODE /D_UNICODE /DNOMINMAX ^
    "%ROOT%src\tray_app.cpp" ^
    "%ROOT%src\tray_overlay.cpp" ^
    /Fo"%BUILD%\obj64\\" ^
    /Fe:"%BUILD%\MspyNoInlineTray.exe" ^
    /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib shell32.lib advapi32.lib ole32.lib
if errorlevel 1 exit /b 1
endlocal

setlocal
echo === Building x86 DLL ===
call "%VCVARS32%" >nul
cl /nologo /LD /EHsc /utf-8 /std:c++17 /O2 /MT /W3 /DUNICODE /D_UNICODE /DNOMINMAX ^
    "%ROOT%src\dllmain.cpp" ^
    "%ROOT%src\text_service.cpp" ^
    "%ROOT%src\shadow_store.cpp" ^
    "%ROOT%src\preedit_window.cpp" ^
    "%ROOT%src\ui_hijack_guard.cpp" ^
    /Fo"%BUILD%\obj32\\" ^
    /Fe:"%BUILD%\MspyNoInline_x86.dll" ^
    /link /DEF:"%ROOT%src\exports.def" ole32.lib oleaut32.lib user32.lib gdi32.lib advapi32.lib comctl32.lib imm32.lib uuid.lib
if errorlevel 1 exit /b 1
endlocal

echo === Build succeeded! ===
dir /b "%BUILD%\*.dll" "%BUILD%\*.exe"
