@echo off
setlocal

set "_ROOT=%~dp0"
set "_ROOT=%_ROOT:~0,-1%"
set "_ROOT_NO_HASH=%_ROOT:#=%"
if not "%_ROOT_NO_HASH%"=="%_ROOT%" (
    call :BuildFromAlias %*
    exit /b %ERRORLEVEL%
)

set _args=%*
if "%~1"=="-?" set _args=-help
if "%~1"=="/?" set _args=-help

powershell -ExecutionPolicy ByPass -NoProfile -Command "& '%~dp0eng\build.ps1'" %_args%
exit /b %ERRORLEVEL%

:BuildFromAlias
set "_TEMP=%TEMP%"
if "%_TEMP:~-1%"=="\" set "_TEMP=%_TEMP:~0,-1%"
set "_ALIAS=%_TEMP%\nc-runtime"
set "_ALIAS_NO_HASH=%_ALIAS:#=%"
if not "%_ALIAS_NO_HASH%"=="%_ALIAS%" (
    echo ERROR: the TEMP path contains '#'; set TEMP to a path without '#'.
    exit /b 1
)
if exist "%_ALIAS%\." (
    powershell -NoProfile -Command "if ((Get-Item -LiteralPath '%_ALIAS%').Target -ne '%_ROOT%') { exit 1 }"
    if errorlevel 1 (
        echo ERROR: "%_ALIAS%" already exists but does not point to "%_ROOT%".
        echo Remove it or set TEMP to a different directory.
        exit /b 1
    )
) else (
    cmd /c mklink /J "%_ALIAS%" "%_ROOT%" >nul 2>&1
    if errorlevel 1 (
        echo ERROR: failed to create the junction "%_ALIAS%" -^> "%_ROOT%".
        exit /b 1
    )
)
echo Using "%_ALIAS%" as the build path because "%_ROOT%" contains '#'.
pushd "%_ALIAS%"
call "%_ALIAS%\build.cmd" %*
set "_EXIT=%ERRORLEVEL%"
popd
exit /b %_EXIT%
