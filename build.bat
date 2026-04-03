@echo off
echo Building move_cursor...

where cl >nul 2>&1
if %errorlevel%==0 (
    echo Using MSVC...
    cl /O2 /W3 move_cursor.c user32.lib
    goto :done
)

where gcc >nul 2>&1
if %errorlevel%==0 (
    echo Using GCC...
    gcc -O2 -Wall -o move_cursor.exe move_cursor.c -luser32
    goto :done
)

echo ERROR: No C compiler found.
echo Install one of:
echo   - Visual Studio Build Tools (cl.exe)
echo   - MinGW / MSYS2 (gcc.exe)
echo   - Or use: winget install -e --id GnuWin32.Make
exit /b 1

:done
if exist move_cursor.exe (
    echo.
    echo Build successful: move_cursor.exe
    echo Run with: move_cursor.exe [config.ini]
) else (
    echo Build failed.
)
