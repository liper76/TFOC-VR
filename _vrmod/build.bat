@echo off
rem Builds xinput1_3.dll (x86) and deploys it to ..\BinariesVR
rem Build tools (MinHook, OpenXR SDK, python venv) are shared with the War for Cybertron mod: set TOOLS to override.
setlocal
set ROOT=%~dp0
if "%TOOLS%"=="" set TOOLS=C:\Games\Transformers - War for Cybertron\_vrmod_tools
set XR=%TOOLS%\openxr
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat" >nul || exit /b 1
if not exist "%ROOT%build" mkdir "%ROOT%build"
pushd "%ROOT%build"
cl /nologo /LD /O2 /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS ^
  /I"%XR%\include" ^
  "%ROOT%src\main.cpp" "%ROOT%src\xinput_proxy.cpp" "%ROOT%src\engine.cpp" ^
  /Fe:xinput1_3.dll /link /MAP /DEF:"%ROOT%src\exports.def" user32.lib
set ERR=%ERRORLEVEL%
popd
if not "%ERR%"=="0" exit /b %ERR%
copy /y "%ROOT%build\xinput1_3.dll" "%ROOT%..\BinariesVR\" >nul || (echo DEPLOY FAILED - game running? & exit /b 1)
copy /y "%XR%\Win32\bin\openxr_loader.dll" "%ROOT%..\BinariesVR\" >nul
echo BUILD OK
