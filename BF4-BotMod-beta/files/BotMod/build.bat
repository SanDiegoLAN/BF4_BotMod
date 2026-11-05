@echo off
:: Builds the BF4 BotMod loader (proxy xinput9_1_0.dll) and the hot-reloadable core (BotModCore.dll), 64-bit,
:: with MinGW-w64 (WinLibs GCC) at C:\mingw64. The BF3 (32-bit) source is kept in src_bf3 for reference.
setlocal
set "PATH=C:\mingw64\bin;%PATH%"
cd /d "%~dp0"
if not exist out mkdir out
gcc -m64 -O2 -Wall -Wno-format-truncation -shared -static-libgcc -o out\xinput9_1_0.dll src\loader.c src\loader.def
if errorlevel 1 exit /b 1
gcc -m64 -O2 -Wall -Wno-format-truncation -shared -static-libgcc -o out\BotModCore.dll src\core.c src\nav.c src\chat.c -lws2_32
if errorlevel 1 exit /b 1
echo Built out\xinput9_1_0.dll and out\BotModCore.dll
