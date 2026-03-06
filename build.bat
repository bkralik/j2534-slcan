@echo off
setlocal EnableExtensions EnableDelayedExpansion

set "PROJECT_DIR=%~dp0"
set "SRC=%PROJECT_DIR%j2534_slcan.c"
set "DEF=%PROJECT_DIR%j2534_slcan.def"
set "CFG=%PROJECT_DIR%j2534_slcan.ini"
set "DO_INSTALL=0"

if "%~1"=="" (
  set "ACTION=all"
) else if /I "%~1"=="install" (
  set "ACTION=install"
) else (
  set "ACTION=%~1"
)

if /I "%ACTION%"=="install" (
  set "DO_INSTALL=1"
  if "%~2"=="" (
    set "ARCH=all"
  ) else (
    set "ARCH=%~2"
  )
) else (
  set "ARCH=%ACTION%"
)

if /I "%ARCH%"=="x86" (
  call :build_arch x86 x86
  if errorlevel 1 exit /b 1
  if %DO_INSTALL%==1 (
    call :install_arch x86
    if errorlevel 1 exit /b 1
  )
) else if /I "%ARCH%"=="x64" (
  call :build_arch x64 x64
  if errorlevel 1 exit /b 1
  if %DO_INSTALL%==1 (
    call :install_arch x64
    if errorlevel 1 exit /b 1
  )
) else if /I "%ARCH%"=="all" (
  call :build_arch x86 x86
  if errorlevel 1 (
    echo Build failed for x86.
    exit /b 1
  )
  if %DO_INSTALL%==1 (
    call :install_arch x86
    if errorlevel 1 (
      echo Install failed for x86.
      exit /b 1
    )
  )
  call :build_arch x64 x64
  if errorlevel 1 (
    echo Build failed for x64.
    exit /b 1
  )
  if %DO_INSTALL%==1 (
    call :install_arch x64
    if errorlevel 1 (
      echo Install failed for x64.
      exit /b 1
    )
  )
) else (
  echo Unsupported architecture: %ARCH%
  if /I "%ACTION%"=="install" (
    echo Usage: build.bat install [x86^|x64^|all]
  ) else (
    echo Usage: build.bat [x86^|x64^|all]
  )
  exit /b 1
)

if %DO_INSTALL%==1 (
  echo Install complete.
) else (
  echo Build complete.
)
exit /b 0

:build_arch
set "BITS=%~1"
set "VC_BITS=%~2"
if /I "%BITS%"=="x64" (
  set "OUT=%PROJECT_DIR%j2534_slcan_x64.dll"
) else (
  set "OUT=%PROJECT_DIR%j2534_slcan_x86.dll"
)

echo.
echo ===== Building %BITS% DLL =====
echo Output: !OUT!
call :ensure_msvc_env "%VC_BITS%"
if errorlevel 1 (
  echo Error: MSVC toolchain not available for %BITS%.
  exit /b 1
)

cl /nologo /W4 /O2 /LD "%SRC%" /link /DEF:"%DEF%" /OUT:"!OUT!"
if errorlevel 1 (
  echo Build failed for %BITS%.
  exit /b 1
)
echo Built !OUT!
exit /b 0

:install_arch
set "BITS=%~1"
if /I "%BITS%"=="x64" (
  set "OUT=%PROJECT_DIR%j2534_slcan_x64.dll"
  set "INSTALL_DIR=%ProgramFiles%\j2534-slcan"
) else (
  set "OUT=%PROJECT_DIR%j2534_slcan_x86.dll"
  set "INSTALL_DIR=%ProgramFiles(x86)%\j2534-slcan"
)

if not exist "!OUT!" (
  echo DLL missing: !OUT!
  echo Build step may have failed for %BITS%.
  exit /b 1
)

if not exist "!INSTALL_DIR!" mkdir "!INSTALL_DIR!"
if not exist "!INSTALL_DIR!" (
  echo ERROR: Unable to create install directory "!INSTALL_DIR!".
  exit /b 1
)

echo.
echo ===== Installing %BITS% DLL to !INSTALL_DIR! =====
copy /Y "!OUT!" "!INSTALL_DIR!" >nul
if errorlevel 1 (
  echo ERROR: Failed to copy DLL to "!INSTALL_DIR!". Run this command from an elevated prompt.
  exit /b 1
)

if exist "%CFG%" (
  copy /Y "%CFG%" "!INSTALL_DIR!" >nul
)

echo Installed !OUT! into !INSTALL_DIR!
exit /b 0

:ensure_msvc_env
set "TARGET_ARCH=%~1"
set "VCVARSALL="

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" set "VSWHERE=%ProgramFiles%\Microsoft Visual Studio\Installer\vswhere.exe"

if exist "%VSWHERE%" (
  for /f "delims=" %%I in ('"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath') do set "VSTOOLS_ROOT=%%I"
)

if defined VSTOOLS_ROOT (
  set "VCVARSALL=%VSTOOLS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat"
)

if not exist "%VCVARSALL%" (
  set "VCVARSALL=%ProgramFiles%\Microsoft Visual Studio\BuildTools\VC\Auxiliary\Build\vcvarsall.bat"
)
if not exist "%VCVARSALL%" (
  set "VCVARSALL=%ProgramFiles(x86)%\Microsoft Visual Studio\BuildTools\VC\Auxiliary\Build\vcvarsall.bat"
)
if not exist "%VCVARSALL%" (
  set "VCVARSALL=%ProgramFiles%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat"
)
if not exist "%VCVARSALL%" (
  set "VCVARSALL=%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat"
)

if exist "%VCVARSALL%" (
  echo Initializing MSVC environment for %TARGET_ARCH%
  call "%VCVARSALL%" %TARGET_ARCH%
)

where cl >nul 2>nul
if errorlevel 1 (
  echo ERROR: cl.exe is not available. Install Visual Studio Build Tools with C++ workload.
  exit /b 1
)
exit /b 0
