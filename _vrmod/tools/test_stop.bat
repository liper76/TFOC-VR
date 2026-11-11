@echo off
rem Ends the test run started by test_start.bat (test_stop.ps1); output in backup\test_stop.out
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0test_stop.ps1" > "%~dp0..\backup\test_stop.out" 2>&1
