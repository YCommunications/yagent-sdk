@echo off
rem Build every plugin under this directory on Windows, from Command Prompt
rem or PowerShell -- no bash. The work is done by build.ps1 beside this file
rem (the Windows counterpart of build.sh); this wrapper only runs it with
rem Windows PowerShell, whatever the machine's execution policy, and passes
rem every argument through. Same flags as build.sh, plus --arch:
rem
rem   build.bat
rem   build.bat --clean --only template
rem   build.bat --skip-tests --arch x86_64
rem   build.bat --help
setlocal
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0build.ps1" %*
exit /b %ERRORLEVEL%
