@echo off
title Alan Wake 2 - Seamless Co-op Client
cd /d "%~dp0"
where pythonw >nul 2>&1
if %errorlevel%==0 (
    start "" pythonw "%~dp0tools\aw2_coop_client.py" %*
) else (
    python "%~dp0tools\aw2_coop_client.py" %*
)
