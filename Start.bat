@echo off
setlocal
cd /d "%~dp0"
chcp 65001 >nul
if exist ".venv\Scripts\python.exe" goto :run
py -3.11 -c "import sys" >nul 2>&1
if not errorlevel 1 (
    py -3.11 -m venv .venv
    goto :run
)
python -c "import sys; raise SystemExit(sys.version_info < (3, 11))" >nul 2>&1
if not errorlevel 1 (
    python -m venv .venv
    goto :run
)
echo Zainstaluj Python 3.11 lub nowszy, a potem uruchom ponownie Start.bat.
echo https://www.python.org/downloads/windows/
pause
exit /b 1
:run
if not exist ".venv\Scripts\python.exe" goto :failed
".venv\Scripts\python.exe" launcher.py %*
if errorlevel 1 goto :failed
exit /b 0
:failed
echo.
echo Wystapil blad. Sprawdz komunikat powyzej.
pause
exit /b 1
