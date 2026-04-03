@echo off
call "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
cd /d "%~dp0"
cl /O2 /W3 move_cursor.c user32.lib shell32.lib
if exist move_cursor.exe (
    echo.
    echo Build OK: move_cursor.exe
) else (
    echo Build FAILED.
)
pause
