@echo off
chcp 65001 >nul
cd /d "%~dp0"

set "PY=python"
python -c "import PIL, tkinter" >nul 2>nul
if errorlevel 1 set "PY=C:\Users\Atri\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe"

"%PY%" xpk_gui.py
if errorlevel 1 pause
