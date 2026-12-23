@echo off
setlocal
set "GAME=%~1"
if "%GAME%"=="" set /p "GAME=Drag your FIFA 17 folder here and press Enter: "
set "GAME=%GAME:"=%"
if not exist "%GAME%\FIFA17.exe" (echo FIFA17.exe not found in "%GAME%". & pause & exit /b 1)
del /q "%GAME%\xinput1_4.dll" "%GAME%\F17_8.ini" "%GAME%\F17_8.log" 2>nul
if exist "%GAME%\xinput1_4.dll.F17_8_backup" ren "%GAME%\xinput1_4.dll.F17_8_backup" xinput1_4.dll
echo F17_8 removed.
pause
