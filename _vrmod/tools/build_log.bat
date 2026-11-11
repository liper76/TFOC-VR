@echo off
rem build.bat with its output kept in ..\build_out.log (same as ..\build_log.bat; here next to the test launchers)
call "%~dp0..\build.bat" > "%~dp0..\build_out.log" 2>&1
echo exit=%ERRORLEVEL%>> "%~dp0..\build_out.log"
