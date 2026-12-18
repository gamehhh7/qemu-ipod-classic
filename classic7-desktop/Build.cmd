@echo off
setlocal
pushd "%~dp0" || exit /b 1
echo Classic 7 Desktop ^| Windows x64
echo Building the portable application from source. First run needs HTTPS.
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0standalone\bootstrap.ps1" %*
set "result=%errorlevel%"
if not "%result%"=="0" echo Build failed. See the first error above.
popd
if not defined CLASSIC7_NO_PAUSE pause
exit /b %result%
