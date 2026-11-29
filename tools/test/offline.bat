@echo off
rem Compile/run implementation regression without loading the game or touching saves.
setlocal
set ROOT=%~dp0..\..
if "%VCVARS%"=="" set VCVARS=D:\TOOLS\VS\VS\VC\Auxiliary\Build\vcvars64.bat
if not exist "%VCVARS%" ( echo Set VCVARS to vcvars64.bat & exit /b 1 )
call "%VCVARS%" >nul || exit /b 1
if not exist "%ROOT%\build" mkdir "%ROOT%\build"
pushd "%ROOT%\build"
cl /nologo /O2 /utf-8 /EHsc /W3 /std:c++17 "%ROOT%\tools\test\native_regression.cpp" /link user32.lib gdi32.lib winmm.lib ole32.lib /OUT:native_regression.exe
if errorlevel 1 ( popd & exit /b 1 )
native_regression.exe
set ERR=%ERRORLEVEL%
popd
exit /b %ERR%
