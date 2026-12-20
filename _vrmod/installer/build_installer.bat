@echo off
rem Builds both setups (run ..\build.bat first so _vrmod\build\xinput1_3.dll & tfocvr_steam_bridge.exe are fresh):
rem   1) ..\dist\TFOC-VR-Setup.exe             (full VR + Multiplayer)
rem   2) ..\dist\TFOC-VR-Multiplayer-Setup.exe (flatscreen PC Multiplayer Companion)
rem Needs only the .NET Framework 4 compiler that ships with Windows.
setlocal
set HERE=%~dp0
set GAME=%HERE%..\..\
if "%TOOLS%"=="" set TOOLS=C:\Games\Transformers - War for Cybertron\_vrmod_tools
set CSC=%WINDIR%\Microsoft.NET\Framework\v4.0.30319\csc.exe
set STAGE=%HERE%..\build\setup
if not exist "%STAGE%" mkdir "%STAGE%"
if not exist "%HERE%..\dist" mkdir "%HERE%..\dist"

rem Generate controller layout diagrams (also kept in _vrmod\docs for GitHub READMEs)
"%CSC%" /nologo /codepage:65001 /target:exe /r:System.Drawing.dll /out:"%STAGE%\ControlsImage.exe" "%HERE%ControlsImage.cs" || exit /b 1
"%STAGE%\ControlsImage.exe" "%HERE%..\docs" "%HERE%..\docs\controllers_photo.png" || exit /b 1

rem Stage shared binaries & configs directly from fresh build outputs
copy /y "%HERE%..\build\xinput1_3.dll" "%STAGE%\xinput1_3.dll" >nul || exit /b 1
copy /y "%HERE%..\build\tfocvr_steam_bridge.exe" "%STAGE%\tfocvr_steam_bridge.exe" >nul || exit /b 1
copy /y "%HERE%..\build\tfocvr_xrprobe.exe" "%STAGE%\tfocvr_xrprobe.exe" >nul || exit /b 1
copy /y "%HERE%files\Steam_api.dll" "%STAGE%\Steam_api.dll" >nul || exit /b 1
copy /y "%TOOLS%\openxr\Win32\bin\openxr_loader.dll" "%STAGE%\openxr_loader.dll" >nul || exit /b 1
copy /y "%GAME%BinariesVR\D3D9.dll" "%STAGE%\D3D9.dll" >nul || exit /b 1
copy /y "%GAME%BinariesVR\dgVoodoo.conf" "%STAGE%\dgVoodoo.conf" >nul || exit /b 1
copy /y "%HERE%files\dgVoodoo_mp.conf" "%STAGE%\dgVoodoo_mp.conf" >nul || exit /b 1
copy /y "%HERE%files\tfocvr_mp.ini" "%STAGE%\tfocvr_mp.ini" >nul || exit /b 1
> "%STAGE%\steam_bridge_appid.txt" echo 480

rem Stage VR menu room cubemaps
copy /y "%GAME%BinariesVR\menu_rooms\ark_hangar.jpg" "%STAGE%\ark_hangar.jpg" >nul || exit /b 1
copy /y "%GAME%BinariesVR\menu_rooms\ark_bridge.jpg" "%STAGE%\ark_bridge.jpg" >nul || exit /b 1
copy /y "%GAME%BinariesVR\menu_rooms\cybertron_deck.jpg" "%STAGE%\cybertron_deck.jpg" >nul || exit /b 1

rem Stage VR/MP button icon pack (vr_icons) and progression-safe All-DLC Unlocker
powershell -NoProfile -Command "if (Test-Path '%STAGE%\vr_icons.zip') { Remove-Item '%STAGE%\vr_icons.zip' -Force }; Compress-Archive -Path '%HERE%..\assets\vr_icons\*' -DestinationPath '%STAGE%\vr_icons.zip' -Force" || exit /b 1
powershell -NoProfile -Command "if (Test-Path '%STAGE%\cosmetic_dlc.zip') { Remove-Item '%STAGE%\cosmetic_dlc.zip' -Force }; Compress-Archive -Path '%HERE%files\cosmetic\*' -DestinationPath '%STAGE%\cosmetic_dlc.zip' -Force" || exit /b 1

rem Stage launchers and guides
copy /y "%HERE%files\Launch VR.bat" "%STAGE%\launch_en.bat" >nul || exit /b 1
copy /y "%HERE%files\Launch VR.bat" "%STAGE%\launch_ru.bat" >nul || exit /b 1
copy /y "%HERE%files\Launch Multiplayer.bat" "%STAGE%\launch_mp.bat" >nul || exit /b 1
copy /y "%HERE%files\readme_en.txt" "%STAGE%\readme_en.txt" >nul || exit /b 1
copy /y "%HERE%files\readme_ru.txt" "%STAGE%\readme_ru.txt" >nul || exit /b 1
copy /y "%HERE%files\readme_mp_en.txt" "%STAGE%\readme_mp_en.txt" >nul || exit /b 1
copy /y "%HERE%files\readme_mp_ru.txt" "%STAGE%\readme_mp_ru.txt" >nul || exit /b 1

rem 1) Full VR + Multiplayer Installer
set R_VR=
for %%f in (xinput1_3.dll openxr_loader.dll D3D9.dll dgVoodoo.conf tfocvr_steam_bridge.exe tfocvr_xrprobe.exe Steam_api.dll steam_bridge_appid.txt ark_hangar.jpg ark_bridge.jpg cybertron_deck.jpg vr_icons.zip cosmetic_dlc.zip launch_en.bat launch_ru.bat readme_en.txt readme_ru.txt) do call set R_VR=%%R_VR%% /resource:"%STAGE%\%%f",%%f
set R_VR=%R_VR% /resource:"%HERE%..\docs\controls_en.png",controls_en.png /resource:"%HERE%..\docs\controls_ru.png",controls_ru.png
"%CSC%" /nologo /codepage:65001 /target:winexe /optimize+ /r:System.Windows.Forms.dll /r:System.Drawing.dll /r:System.IO.Compression.dll /r:System.IO.Compression.FileSystem.dll %R_VR% /out:"%HERE%..\dist\TFOC-VR-Setup.exe" "%HERE%Installer.cs" || exit /b 1

rem 2) Multiplayer Companion (Flatscreen Non-VR PC) Installer
set R_MP=
for %%f in (xinput1_3.dll openxr_loader.dll D3D9.dll dgVoodoo_mp.conf tfocvr_mp.ini tfocvr_steam_bridge.exe Steam_api.dll steam_bridge_appid.txt vr_icons.zip cosmetic_dlc.zip launch_mp.bat readme_mp_en.txt readme_mp_ru.txt) do call set R_MP=%%R_MP%% /resource:"%STAGE%\%%f",%%f
"%CSC%" /nologo /codepage:65001 /target:winexe /optimize+ /define:MP_ONLY /r:System.Windows.Forms.dll /r:System.Drawing.dll /r:System.IO.Compression.dll /r:System.IO.Compression.FileSystem.dll %R_MP% /out:"%HERE%..\dist\TFOC-VR-Multiplayer-Setup.exe" "%HERE%Installer.cs" || exit /b 1

echo SETUP OK: _vrmod\dist\TFOC-VR-Setup.exe
echo SETUP OK: _vrmod\dist\TFOC-VR-Multiplayer-Setup.exe
