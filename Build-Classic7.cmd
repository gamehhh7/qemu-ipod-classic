@echo off
setlocal
call "%~dp0classic7-desktop\Build.cmd" %*
exit /b %errorlevel%
