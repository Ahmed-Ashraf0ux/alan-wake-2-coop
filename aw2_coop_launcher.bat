@echo off
setlocal
cd /d "%~dp0"
python -I "%~dp0tools\aw2_coop_launcher.py" %*
if "%1"=="" pause
