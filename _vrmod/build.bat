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
cl /nologo /MP /LD /O2 /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS ^
  /I"%MH%\include" /I"%XR%\include" ^
  "%ROOT%src\main.cpp" "%ROOT%src\xinput_proxy.cpp" "%ROOT%src\engine.cpp" "%ROOT%src\net.cpp" "%ROOT%src\netui.cpp" "%ROOT%src\serverbrowser.cpp" "%ROOT%src\bossmode.cpp" "%ROOT%src\sdk_mods.cpp" "%ROOT%src\sdk_render.cpp" "%ROOT%src\vr.cpp" "%ROOT%src\wristhud.cpp" "%ROOT%src\menuroom.cpp" "%ROOT%src\customchar.cpp" "%ROOT%src\vrkeyboard.cpp" "%ROOT%src\voice.cpp" "%ROOT%src\textchat.cpp" "%ROOT%src\progression.cpp" "%ROOT%src\registry.cpp" "%ROOT%src\debug.cpp" "%ROOT%src\focus.cpp" "%ROOT%src\camera.cpp" "%ROOT%src\body.cpp" "%ROOT%src\config.cpp" "%ROOT%src\d3d9modes.cpp" "%ROOT%src\hud.cpp" "%ROOT%src\weapons.cpp" "%ROOT%src\ui.cpp" "%ROOT%src\gfx.cpp" "%ROOT%src\pull.cpp" "%ROOT%src\grenades.cpp" "%ROOT%src\plant.cpp" "%ROOT%src\lever.cpp" "%ROOT%src\fuse.cpp" "%ROOT%src\designator.cpp" "%ROOT%src\inputblock.cpp" "%ROOT%src\movie.cpp" "%ROOT%src\sound.cpp" ^
  "%MH%\src\buffer.c" "%MH%\src\hook.c" "%MH%\src\trampoline.c" "%MH%\src\hde\hde32.c" ^
  /Fe:xinput1_3.dll /link /MAP /DEF:"%ROOT%src\exports.def" "%XR%\Win32\lib\openxr_loader.lib" d3d11.lib dxgi.lib user32.lib gdi32.lib dxguid.lib windowscodecs.lib ole32.lib ws2_32.lib avrt.lib
set ERR=%ERRORLEVEL%
if "%ERR%"=="0" cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS ^
  "%ROOT%src\steam_bridge.cpp" /Fe:tfocvr_steam_bridge.exe /link user32.lib ws2_32.lib
if not "%ERRORLEVEL%"=="0" set ERR=%ERRORLEVEL%
if "%ERR%"=="0" cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS ^
  /I"%XR%\include" "%ROOT%src\xrprobe.cpp" /Fe:tfocvr_xrprobe.exe /link "%XR%\Win32\lib\openxr_loader.lib" advapi32.lib
if not "%ERRORLEVEL%"=="0" set ERR=%ERRORLEVEL%
popd
if not "%ERR%"=="0" exit /b %ERR%
copy /y "%ROOT%build\xinput1_3.dll" "%ROOT%..\BinariesVR\" >nul || (echo DEPLOY FAILED - game running? & exit /b 1)
copy /y "%XR%\Win32\bin\openxr_loader.dll" "%ROOT%..\BinariesVR\" >nul
copy /y "%ROOT%build\tfocvr_xrprobe.exe" "%ROOT%..\BinariesVR\" >nul || (echo XRPROBE DEPLOY FAILED & exit /b 1)
if not exist "%ROOT%..\BinariesVR\steam_bridge" mkdir "%ROOT%..\BinariesVR\steam_bridge"
copy /y "%ROOT%build\tfocvr_steam_bridge.exe" "%ROOT%..\BinariesVR\steam_bridge\" >nul || (echo BRIDGE DEPLOY FAILED & exit /b 1)
copy /y "%ROOT%installer\files\Steam_api.dll" "%ROOT%..\BinariesVR\steam_bridge\" >nul || (echo STEAM_API DEPLOY FAILED & exit /b 1)
if not exist "%ROOT%..\BinariesVR\steam_bridge\steam_appid.txt" (echo 480>"%ROOT%..\BinariesVR\steam_bridge\steam_appid.txt")
if exist "%ROOT%..\BinariesVR\vr_icons" rmdir /s /q "%ROOT%..\BinariesVR\vr_icons"
if exist "%ROOT%assets\vr_icons" xcopy /e /i /y /q "%ROOT%assets\vr_icons" "%ROOT%..\BinariesVR\vr_icons" >nul
echo BUILD OK
