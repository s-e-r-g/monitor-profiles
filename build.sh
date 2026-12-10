#!/bin/sh
# Cross-compile on Linux with MinGW-w64
mkdir -p build
x86_64-w64-mingw32-windres app.rc -O coff -o build/app.res
x86_64-w64-mingw32-g++ -Os -std=c++17 -municode -mwindows -static -s main.cpp build/app.res \
  -o build/MonitorProfiles.exe -luser32 -lshell32 -lgdi32 -ladvapi32 -lcomctl32
# Installer (needs NSIS: apt install nsis, or makensis.exe on Windows)
makensis -V2 installer.nsi
