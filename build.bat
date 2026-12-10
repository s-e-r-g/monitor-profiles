@echo off
rem Build with Visual Studio (run from "x64 Native Tools Command Prompt")
rc /nologo /fo app.res app.rc
cl /nologo /O2 /EHsc /std:c++17 /DUNICODE /D_UNICODE main.cpp app.res /Fe:MonitorProfiles.exe /link /SUBSYSTEM:WINDOWS user32.lib shell32.lib gdi32.lib advapi32.lib comctl32.lib
rem Installer (needs NSIS from https://nsis.sourceforge.io)
if not exist out mkdir out
makensis installer.nsi
