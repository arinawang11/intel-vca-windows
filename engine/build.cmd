@echo off
rem Build the host-side engine and its tests.  Everything is C17, x64.
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
pushd "%~dp0"
if not exist build mkdir build

cl /nologo /W4 /std:c17 /I"%~dp0include" /Fo:build\ /Fe:build\proto_selftest.exe ^
    tests\proto_selftest.c
if errorlevel 1 goto :fail

cl /nologo /W4 /std:c17 /I"%~dp0include" /Fo:build\ /Fe:build\dp_test.exe ^
    tests\dp_test.c src\vca_engine.c
if errorlevel 1 goto :fail

cl /nologo /W4 /std:c17 /I"%~dp0include" /Fo:build\ /Fe:build\kvec_test.exe ^
    tests\kvec_test.c src\vca_kvec.c
if errorlevel 1 goto :fail

cl /nologo /W4 /std:c17 /I"%~dp0include" /Fo:build\ /Fe:build\vring_test.exe ^
    tests\vring_test.c src\vca_vring.c
if errorlevel 1 goto :fail

cl /nologo /W4 /std:c17 /I"%~dp0include" /Fo:build\ /Fe:build\sim_test.exe ^
    tests\sim_test.c src\vca_sim.c src\vca_engine.c src\vca_kvec.c src\vca_vring.c src\vca_net.c
if errorlevel 1 goto :fail

cl /nologo /W4 /std:c17 /I"%~dp0include" /Fo:build\ /Fe:build\net_test.exe ^
    tests\net_test.c src\vca_net.c
if errorlevel 1 goto :fail

cl /nologo /W4 /std:c17 /I"%~dp0include" /Fo:build\ /Fe:build\netdev_test.exe ^
    tests\netdev_test.c src\vca_net_dev.c src\vca_net.c src\vca_kvec.c ^
    src\vca_vring.c src\vca_engine.c src\vca_sim.c
if errorlevel 1 goto :fail

cl /nologo /W4 /std:c17 /I"%~dp0include" /Fo:build\ /Fe:build\probe.exe ^
    build\probe.c src\vca_net_dev.c src\vca_net.c src\vca_kvec.c ^
    src\vca_vring.c src\vca_engine.c
if errorlevel 1 goto :fail

cl /nologo /W4 /std:c17 /I"%~dp0include" /Fo:build\ /Fe:build\blk_test.exe ^
    tests\blk_test.c src\vca_blk.c src\vca_blk_media.c
if errorlevel 1 goto :fail

rem Prints the GUID vca_tap.c derives per adapter name.  A collision here is
rem invisible until WintunCreateAdapter() fails with ERROR_ALREADY_EXISTS.
cl /nologo /W4 /std:c17 /Fo:build\ /Fe:build\guid_test.exe tests\guid_test.c
if errorlevel 1 goto :fail

rem The Wintun bridge runs in user mode against wintun.dll; this test needs the
rem driver present, so it is built here and run separately.
cl /nologo /W4 /std:c17 /I"%~dp0include" /I"%~dp0third_party\wintun" ^
    /Fo:build\ /Fe:build\tap_test.exe ^
    tests\tap_test.c src\vca_tap.c iphlpapi.lib
if errorlevel 1 goto :fail

rem t9_runner links against the driver's public IOCTL header and setupapi, so
rem it is the one target that is not portable to the simulator.  vca_tap.c
rem pulls in wintun.h (third_party) and loads wintun.dll at run time, so no
rem import library is needed.
cl /nologo /W4 /std:c17 /I"%~dp0include" /I"%~dp0..\driver" ^
    /I"%~dp0third_party\wintun" ^
    /Fo:build\ /Fe:build\t9_runner.exe ^
    tools\t9_runner.c src\vca_net_io_real.c src\vca_net_dev.c src\vca_net.c ^
    src\vca_kvec.c src\vca_vring.c src\vca_engine.c src\vca_tap.c ^
    setupapi.lib iphlpapi.lib
if errorlevel 1 goto :fail
rem Wintun is loaded by name at run time and is deliberately not linked, so the
rem DLL has to sit beside the executable.
copy /y "%~dp0third_party\wintun\wintun.dll" "%~dp0build\wintun.dll" >nul 2>&1

popd
exit /b 0

:fail
popd
exit /b 1
