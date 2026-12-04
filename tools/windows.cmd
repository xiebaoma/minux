@echo off
setlocal DisableDelayedExpansion

set "TARGET=run"
set "DISK_ARG=build/disk.ext2"
set "DISK_PREREQ=build/disk.ext2"
if "%~1"=="" goto tools
set "DISK_ARG="
set "DISK_PREREQ="
if /i "%~1"=="--no-disk" (
    if not "%~2"=="" goto usage
    goto tools
)
if /i "%~1"=="--build-only" (
    if not "%~2"=="" goto usage
    set "TARGET=build/windows/minux.elf"
    goto tools
)
if /i not "%~1"=="--disk" goto usage
if "%~2"=="" goto usage
if not "%~3"=="" goto usage
if not exist "%~f2" goto invalid_disk
set "DISK_ATTR=%~a2"
if /i "%DISK_ATTR:~0,1%"=="d" goto invalid_disk

rem QEMU uses doubled commas in drive options. sh expands the path as data.
set "MINUX_EXT2_IMAGE=%~f2"
set "MINUX_EXT2_IMAGE=%MINUX_EXT2_IMAGE:\=/%"
set "MINUX_EXT2_IMAGE=%MINUX_EXT2_IMAGE:,=,,%"
set "DISK_ARG=$${MINUX_EXT2_IMAGE}"
goto tools

:usage
>&2 echo Usage: windows.cmd [--build-only ^| --no-disk ^| --disk "path\to\disk.ext2"]
exit /b 2

:invalid_disk
>&2 echo Cannot find the ext2 image "%~f2".
exit /b 1

:tools
if not defined MINUX_ZIG_DIR if exist "C:\DevTools\zig-x86_64-windows-0.15.2\zig.exe" set "MINUX_ZIG_DIR=C:\DevTools\zig-x86_64-windows-0.15.2"
if not defined MINUX_SH_DIR if exist "%ProgramFiles%\Git\usr\bin\sh.exe" set "MINUX_SH_DIR=%ProgramFiles%\Git\usr\bin"
if not defined MINUX_QEMU_DIR if exist "%ProgramFiles%\qemu\qemu-system-riscv64.exe" set "MINUX_QEMU_DIR=%ProgramFiles%\qemu"
if not defined MINUX_QEMU_DIR if exist "C:\DevTools\qemu\qemu-system-riscv64.exe" set "MINUX_QEMU_DIR=C:\DevTools\qemu"
if not defined MINUX_MAKE if exist "C:\DevTools\mingw64\bin\mingw32-make.exe" set "MINUX_MAKE=C:\DevTools\mingw64\bin\mingw32-make.exe"

if defined MINUX_QEMU_DIR set "PATH=%MINUX_QEMU_DIR%;%PATH%"
if defined MINUX_ZIG_DIR set "PATH=%MINUX_ZIG_DIR%;%PATH%"
if defined MINUX_SH_DIR set "PATH=%MINUX_SH_DIR%;%PATH%"
set "PATH=%SystemRoot%\System32;%PATH%"

if not defined MINUX_PYTHON (
    where.exe /q py.exe && set "MINUX_PYTHON=py.exe"
    if not defined MINUX_PYTHON if exist "%LOCALAPPDATA%\Programs\Python\Python313\python.exe" set "MINUX_PYTHON=%LOCALAPPDATA%\Programs\Python\Python313\python.exe"
    if not defined MINUX_PYTHON set "MINUX_PYTHON=python.exe"
)
set "MINUX_PYTHON=%MINUX_PYTHON:\=/%"

if defined DISK_PREREQ if not exist "%~dp0..\build\disk.ext2" (
    "%MINUX_PYTHON%" -c "import sys; sys.exit(sys.version_info < (3, 9))" >nul 2>&1 || (
        >&2 echo Python 3.9 or newer is needed to create build/disk.ext2. Install Python or set MINUX_PYTHON.
        exit /b 1
    )
)

if not defined MINUX_MAKE (
    where.exe /q mingw32-make.exe && set "MINUX_MAKE=mingw32-make.exe"
    if not defined MINUX_MAKE set "MINUX_MAKE=make.exe"
)
if not exist "%MINUX_MAKE%" (
    where.exe /q "%MINUX_MAKE%" || (
        >&2 echo GNU Make was not found. Set MINUX_MAKE or add it to PATH.
        exit /b 1
    )
)
for %%T in (zig.exe sh.exe) do (
    where.exe /q %%T || (
        >&2 echo %%T was not found. See the Windows setup in docs/BUILD.md.
        exit /b 1
    )
)
if "%TARGET%"=="run" (
    where.exe /q qemu-system-riscv64.exe || (
        >&2 echo qemu-system-riscv64.exe was not found. See the Windows setup in docs/BUILD.md.
        exit /b 1
    )
)

pushd "%~dp0.." || exit /b 1

rem The kernel executes at its physical address before enabling Sv39.
"%MINUX_MAKE%" -j8 ^
    "SHELL=sh.exe" "MINUX_WINDOWS_BUILD=1" "ARCH_BUILD_DIR=build/windows" ^
    "DISK=%DISK_ARG%" "BOOT_DISK_PREREQ=%DISK_PREREQ%" ^
    "CC=zig cc -target riscv64-freestanding-none" "LD=zig ld.lld" "AR=zig ar" ^
    "ARCH_KERNEL_CFLAGS=-mcpu=baseline_rv64+m+a+c-d-f+zicsr+zifencei -fno-jump-tables" ^
    "ARCH_USER_CFLAGS=-mcpu=baseline_rv64+m+a+c-d-f" ^
    "CPIO_CREATE=tar.exe -c --format=newc --no-recursion -T -" "%TARGET%"
set "STATUS=%ERRORLEVEL%"
popd
exit /b %STATUS%
