@echo off
rem Runs build.bat and keeps its output in build_out.log (for sessions that can only start files and read them back).
cd /d "%~dp0"
call "%~dp0build.bat" > "%~dp0build_out.log" 2>&1
echo exit=%ERRORLEVEL%>> "%~dp0build_out.log"
