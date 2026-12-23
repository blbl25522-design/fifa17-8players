@echo off
setlocal
cd /d "%~dp0"
if not exist "%~dp0xinput1_4.dll" (echo xinput1_4.dll is missing next to this file. & pause & exit /b 1)
set "GAME=%~1"
if "%GAME%"=="" set /p "GAME=Drag your FIFA 17 folder here (the one with FIFA17.exe) and press Enter: "
set "GAME=%GAME:"=%"
if not exist "%GAME%\FIFA17.exe" (echo FIFA17.exe not found in "%GAME%". & pause & exit /b 1)
tasklist /fi "imagename eq FIFA17.exe" | find /i "FIFA17.exe" >nul && (echo Close FIFA 17 first. & pause & exit /b 1)
if exist "%GAME%\xinput1_4.dll" if not exist "%GAME%\xinput1_4.dll.F17_8_backup" copy /y "%GAME%\xinput1_4.dll" "%GAME%\xinput1_4.dll.F17_8_backup" >nul
copy /y "%~dp0xinput1_4.dll" "%GAME%\" >nul || (echo Copy failed. Try running as administrator. & pause & exit /b 1)
copy /y "%~dp0F17_8.ini" "%GAME%\" >nul
echo.
echo F17_8 installed in "%GAME%".
echo Connect all controllers BEFORE starting the game.
pause
