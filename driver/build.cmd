@echo off
rem Build vcawf.sys.  Usage: build.cmd [Debug|Release]
setlocal
set CONFIG=%~1
if "%CONFIG%"=="" set CONFIG=Debug

call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if errorlevel 1 exit /b 1

msbuild "%~dp0vcawf.vcxproj" /p:Configuration=%CONFIG% /p:Platform=x64 /m
exit /b %errorlevel%
