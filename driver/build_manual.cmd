@echo off
rem Manual KMDF build - the WDK VS integration (WindowsKernelModeDriver10.0
rem platform toolset) is not installed on this machine, so drive cl/link
rem directly against the WDK headers and the versioned KMDF libraries.
rem Usage: build_manual.cmd [Debug|Release]
setlocal
set CONFIG=%~1
if "%CONFIG%"=="" set CONFIG=Debug

call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1

set "WDKINC=C:\Program Files (x86)\Windows Kits\10\Include\10.0.28000.0"
set "WDKLIB=C:\Program Files (x86)\Windows Kits\10\Lib\10.0.28000.0\km\x64"
set "UCRT=C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0\ucrt"
set "WDFINC=C:\Program Files (x86)\Windows Kits\10\Include\wdf\kmdf\1.15"
set "WDFLIB=C:\Program Files (x86)\Windows Kits\10\Lib\wdf\kmdf\x64\1.15"
set "OUT=<repo>\driver\bin\x64\%CONFIG%"
set "OBJ=<repo>\driver\obj_manual\%CONFIG%"
if not exist "%OUT%" mkdir "%OUT%"
if not exist "%OBJ%" mkdir "%OBJ%"

rem No _WIN32_WINNT / NTDDI_VERSION here: sdkddkver.h defaults both to the
rem newest target, which is what declares ExAllocatePool2.  Pinning them to
rem 0x0A000000 silently downgraded it to an implicit int.
set "DEFS=/D_AMD64_ /DAMD64 /D_WIN64 /DWIN64=1 /DNT /D_KERNEL_MODE=1 /DPOOL_NX_OPTIN=1"
set "INCS=/I"%WDKINC%\km" /I"%WDKINC%\km\crt" /I"%WDKINC%\shared" /I"%UCRT%" /I"%WDFINC%" /I"<repo>\driver""
if /i "%CONFIG%"=="Debug" (
  set "CFLAGS=/Od /Zi /DDBG=1"
) else (
  set "CFLAGS=/O2 /Zi /DDBG=0"
)

pushd "%OBJ%"
for %%F in (Driver Alut Device Ioctl Interrupt Reset) do (
  echo === cl %%F.c ===
  cl /nologo /c /W4 /WX- /GS- /Gy %CFLAGS% %DEFS% %INCS% "<repo>\driver\%%F.c" /Fo"%%F.obj"
  if errorlevel 1 goto :fail
)

echo === link ===
rem /ENTRY:FxDriverEntry, NOT DriverEntry.  FxDriverEntry (wdfdriverentry.lib)
rem calls WdfVersionBind before invoking our DriverEntry; without that binding
rem every WDF API thunk is unbound and the first WdfDriverCreate faults
rem (0xC0000005 -> bugcheck 0x7E, 22 s after boot).
link /nologo /DRIVER /SUBSYSTEM:NATIVE,10.00 /ENTRY:FxDriverEntry /OUT:"%OUT%\vcawf.sys" /PDB:"%OUT%\vcawf.pdb" /DEBUG ^
     /NODEFAULTLIB:LIBCMT /NODEFAULTLIB:LIBCMTD /NODEFAULTLIB:MSVCRT /NODEFAULTLIB:MSVCRTD ^
     /MERGE:_PAGE=PAGE /MERGE:_TEXT=TEXT /SECTION:INIT,d /INCREMENTAL:NO ^
     /LIBPATH:"%WDKLIB%" /LIBPATH:"%WDFLIB%" ^
     ntoskrnl.lib hal.lib wmilib.lib BufferOverflowK.lib wdfldr.lib wdfdriverentry.lib ^
     Driver.obj Alut.obj Device.obj Ioctl.obj Interrupt.obj Reset.obj
if errorlevel 1 goto :fail

popd
echo BUILD OK: %OUT%\vcawf.sys
exit /b 0

:fail
popd
echo BUILD FAILED
exit /b 1
