@echo off
REM SPDX-License-Identifier: GPL-2.0-or-later
setlocal
cd /d "%~dp0"
"%~dp0shadPS4.exe" --big-picture %*
exit /b %errorlevel%
