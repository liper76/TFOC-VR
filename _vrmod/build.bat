@echo off
rem Builds xinput1_3.dll (x86) and deploys it to ..\BinariesVR
rem Build tools (MinHook, OpenXR SDK, python venv) are shared with the War for Cybertron mod: set TOOLS to override.
setlocal
set ROOT=%~dp0
if "%TOOLS%"=="" set TOOLS=C:\Games\Transformers - War for Cybertron\_vrmod_tools
set XR=%TOOLS%\openxr
set MH=%TOOLS%\minhook\minhook-1.3.4
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat" >nul || exit /b 1
if not exist "%ROOT%build" mkdir "%ROOT%build"
pushd "%ROOT%build"
cl /nologo /LD /O2 /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS ^
  /I"%MH%\include" /I"%XR%\include" ^
  "%ROOT%src\main.cpp" "%ROOT%src\xinput_proxy.cpp" "%ROOT%src\engine.cpp" "%ROOT%src\vr.cpp" "%ROOT%src\registry.cpp" "%ROOT%src\debug.cpp" "%ROOT%src\focus.cpp" "%ROOT%src\camera.cpp" "%ROOT%src\body.cpp" "%ROOT%src\config.cpp" "%ROOT%src\d3d9modes.cpp" "%ROOT%src\hud.cpp" "%ROOT%src\weapons.cpp" "%ROOT%src\ui.cpp" "%ROOT%src\gfx.cpp" "%ROOT%src\pull.cpp" "%ROOT%src\grenades.cpp" "%ROOT%src\plant.cpp" "%ROOT%src\lever.cpp" "%ROOT%src\designator.cpp" "%ROOT%src\inputblock.cpp" "%ROOT%src\movie.cpp" "%ROOT%src\sound.cpp" ^
  "%MH%\src\buffer.c" "%MH%\src\hook.c" "%MH%\src\trampoline.c" "%MH%\src\hde\hde32.c" ^
  /Fe:xinput1_3.dll /link /MAP /DEF:"%ROOT%src\exports.def" "%XR%\Win32\lib\openxr_loader.lib" d3d11.lib dxgi.lib user32.lib gdi32.lib dxguid.lib
set ERR=%ERRORLEVEL%
popd
if not "%ERR%"=="0" exit /b %ERR%
copy /y "%ROOT%build\xinput1_3.dll" "%ROOT%..\BinariesVR\" >nul || (echo DEPLOY FAILED - game running? & exit /b 1)
copy /y "%XR%\Win32\bin\openxr_loader.dll" "%ROOT%..\BinariesVR\" >nul
echo BUILD OK
