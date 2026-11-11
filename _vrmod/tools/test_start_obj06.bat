@echo off
rem A MockXR test run on the chapter II OBJ06 save (the lever and the turret); the current saves are backed up and
rem put back by test_stop.bat. Output in backup\test_start.out
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0test_start_save.ps1" -From saves_20261108_221857 > "%~dp0..\backup\test_start.out" 2>&1
