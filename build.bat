@echo off
rem Build with Visual Studio (run from "x64 Native Tools Command Prompt")
if not exist build mkdir build
rc /nologo /fo build\app.res app.rc
cl /nologo /O1 /EHsc /std:c++17 /DUNICODE /D_UNICODE main.cpp build\app.res /Fo:build\ /Fe:build\MonitorProfiles.exe /link /SUBSYSTEM:WINDOWS user32.lib shell32.lib gdi32.lib advapi32.lib comctl32.lib
rem Installer (needs NSIS from https://nsis.sourceforge.io)
makensis installer.nsi
