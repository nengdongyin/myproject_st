@echo off
rem ===========================================================================
rem  PC unit/integration tests - one-shot configure + build + run
rem
rem  Usage:
rem    build.bat           configure + build
rem    build.bat run       configure + build + run all suites (ctest)
rem    build.bat clean     remove the build directory
rem
rem  Toolchain lookup (no absolute path is required - see README section
rem  "Environment setup" - keep this file pure ASCII: cmd.exe reads .bat in the
rem  OEM codepage, non-ASCII bytes here corrupt the parser):
rem    1. env var PC_TEST_TOOLCHAIN_BIN  -> the folder that contains gcc.exe
rem    2. gcc already resolvable on PATH (e.g. running inside "MSYS2 UCRT64")
rem    3. %MSYS2_ROOT%\ucrt64\bin
rem    4. C:\msys64\ucrt64\bin            (most common MSYS2 install location)
rem
rem  gcc on Windows needs the DLLs that sit next to it (cc1.exe etc.), so the
rem  toolchain folder is prepended to PATH for this script only. The test runner
rem  itself is linked with -static, so it runs without that PATH.
rem
rem  NOTE: no goto/labels on purpose - cmd.exe mis-seeks labels in LF-only batch
rem        files, which makes jumps land in the middle of a line.
rem ===========================================================================
setlocal EnableExtensions

set "HERE=%~dp0"
set "BUILD=%HERE%build"

if /i "%~1"=="clean" (
    if exist "%BUILD%" rmdir /s /q "%BUILD%"
    exit /b 0
)

rem ---- 1) make the toolchain reachable on PATH ----
if defined PC_TEST_TOOLCHAIN_BIN (
    set "PATH=%PC_TEST_TOOLCHAIN_BIN%;%PATH%"
) else (
    where gcc >nul 2>nul
    if errorlevel 1 (
        if defined MSYS2_ROOT if exist "%MSYS2_ROOT%\ucrt64\bin\gcc.exe" set "PATH=%MSYS2_ROOT%\ucrt64\bin;%PATH%"
        where gcc >nul 2>nul
        if errorlevel 1 (
            if exist "C:\msys64\ucrt64\bin\gcc.exe" set "PATH=C:\msys64\ucrt64\bin;%PATH%"
            where gcc >nul 2>nul
            if errorlevel 1 (
                echo [pc_tests] ERROR: gcc not found.
                echo   Option A: set the Windows user env var PC_TEST_TOOLCHAIN_BIN to the
                echo             folder holding gcc.exe, e.g.
                echo                 setx PC_TEST_TOOLCHAIN_BIN C:\msys64\ucrt64\bin
                echo             then reopen the terminal / VS Code.
                echo   Option B: run this script from an "MSYS2 UCRT64" shell, where
                echo             gcc / cmake / ninja are already on PATH.
                exit /b 1
            )
        )
    )
)

where cmake >nul 2>nul
if errorlevel 1 (
    echo [pc_tests] ERROR: cmake not found on PATH.
    echo   Install CMake via MSYS2: pacman -S mingw-w64-ucrt-x86_64-cmake
    echo   or add cmake to PATH, then re-run this script.
    exit /b 1
)

rem ---- 2) pick a generator: Ninja if available, else MinGW Makefiles ----
where ninja >nul 2>nul && (set "GEN=Ninja") || (set "GEN=MinGW Makefiles")

echo [pc_tests] generator: %GEN%
cmake -S "%HERE%." -B "%BUILD%" -G "%GEN%"
if errorlevel 1 exit /b 1

cmake --build "%BUILD%" --parallel
if errorlevel 1 exit /b 1

if /i not "%~1"=="run" (
    echo.
    echo [pc_tests] build ok: %BUILD%\bin\pc_test_runner.exe
    echo            run it directly, or use: build.bat run
    exit /b 0
)

rem NOTE: keep this at top level, NOT inside an if (...) block: %ERRORLEVEL% is
rem expanded when the whole block is parsed, so inside a block it would be the
rem stale value and the script would return 0 even when tests fail.
ctest --test-dir "%BUILD%" --output-on-failure
exit /b %ERRORLEVEL%
