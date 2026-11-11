@echo off
rem Starts a MockXR test run (run_test.ps1 -NoContinue: saves backed up, the game off screen); output in backup\test_start.out
if not exist "%~dp0..\backup" mkdir "%~dp0..\backup"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run_test.ps1" -NoContinue > "%~dp0..\backup\test_start.out" 2>&1
