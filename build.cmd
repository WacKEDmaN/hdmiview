@echo off
rem Builds hdmiview.exe (MinGW-w64 g++)
cd /d "%~dp0"
windres hdmiview.rc -O coff -o hdmiview.res || exit /b 1
g++ -std=c++17 -O2 -s -static -municode -mwindows -Wall -Wextra -Wno-missing-field-initializers -o hdmiview.exe hdmiview.cpp hdmiview.res -lmfplat -lmfreadwrite -lmf -lmfuuid -ld2d1 -ldwrite -lwindowscodecs -lhid -lsetupapi -lole32 -loleaut32 -luuid -lcomctl32 -lgdi32 -lshell32 -lshlwapi -lcomdlg32 -lpropsys -lwinmm -lstrmiids -ld3d11 -ldxgi -ldwmapi -luxtheme || exit /b 1
del hdmiview.res
