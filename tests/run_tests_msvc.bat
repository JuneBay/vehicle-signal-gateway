@echo off
rem Build and run the portable unit tests with MSVC on a Windows host.
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist build mkdir build
set SRC=..\common\vsgw_proto.c ..\common\catalogue_gen.c
cl /nologo /W4 /O2 /I..\common /Fobuild\ /Febuild\test_proto.exe test_proto.c %SRC% || exit /b 1
cl /nologo /W4 /O2 /I..\common /Fobuild\ /Febuild\test_vectors.exe test_vectors.c %SRC% || exit /b 1
build\test_proto.exe || exit /b 1
build\test_vectors.exe vectors\frames.txt || exit /b 1
