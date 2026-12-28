@echo off
setlocal

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VCVARS="

if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
    )
)

if defined VCVARS goto :compile
if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" & goto :compile
if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" & goto :compile
if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%ProgramFiles%\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat" & goto :compile
if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%ProgramFiles%\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat" & goto :compile

echo [ERROR] Visual Studio C++ Build Tools (vcvars64.bat) not found.
echo Please install Visual Studio 2022 / Build Tools with "Desktop development with C++".
exit /b 1

:compile
call "%VCVARS%" >nul
cl /nologo /O2 /EHsc /W3 /utf-8 /std:c++17 /await /Brepro "%~dp0ZZZ_HDR_Overlay.cpp" /Fe:"%~dp0ZZZ_HDR_Overlay.exe" /Fo:"%~dp0ZZZ_HDR_Overlay.obj" /link /Brepro
if %errorlevel% neq 0 exit /b %errorlevel%
del /q "%~dp0ZZZ_HDR_Overlay.obj" 2>nul
echo Build succeeded: %~dp0ZZZ_HDR_Overlay.exe
endlocal
