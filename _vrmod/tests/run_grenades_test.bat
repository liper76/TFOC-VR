@echo off
setlocal
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set "VSROOT=%%i"
call "%VSROOT%\VC\Auxiliary\Build\vcvars32.bat" >nul
if errorlevel 1 exit /b 1
set "TESTOUT=%TEMP%\tfocvr_grenades_tests"
if not exist "%TESTOUT%" mkdir "%TESTOUT%"
cl /nologo /EHsc /std:c++17 /W4 "%~dp0grenades_test.cpp" /Fo"%TESTOUT%\grenades_test.obj" /Fe"%TESTOUT%\grenades_test.exe"
if errorlevel 1 exit /b 1
"%TESTOUT%\grenades_test.exe"
exit /b %errorlevel%

