@echo off
setlocal enabledelayedexpansion
pushd "%~dp0" || exit /b 1

set SDK_PATH=..\..\..

for /f "tokens=1-3" %%i in (../project_file/makefile) do (
	if "%%i" equ "SDK_PATH" (
		set SDK_PATH=%%k
	)
)
set SDK_PATH=!SDK_PATH:/=\!
set TOOLS_PATH=!SDK_PATH!\tools
for %%F in ("!TOOLS_PATH!\PACK_UPDATE_TOOL.exe") do set "PACK_TOOL=%%~fF"
if not exist "!PACK_TOOL!" (
    echo Cannot find "!PACK_TOOL!" 1>&2
    popd
    exit /b 1
)
start "" "!PACK_TOOL!"
set "rc=!errorlevel!"
popd
exit /b !rc!
