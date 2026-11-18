@echo off
rem Build and run the portable unit tests with MSVC on a Windows host.
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist build mkdir build
cl /nologo /W4 /O2 /I..\common /Fobuild\ /Febuild\test_proto.exe test_proto.c ..\common\vsgw_proto.c ..\common\catalogue_gen.c || exit /b 1
build\test_proto.exe
