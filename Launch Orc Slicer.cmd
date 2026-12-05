@echo off
setlocal
set "ORC_EXE=%~dp0build\src\Release\orca-slicer.exe"
set "ORC_PROFILE=%~dp0deps\build\anycubic-plugin-test\data"
if not exist "%ORC_EXE%" (
    echo The Orc Slicer release executable is missing.
    exit /b 1
)
if not exist "%ORC_PROFILE%\orca_plugins\anycubic_cloud_any.py\anycubic_cloud_any.py" (
    echo The configured Orc Slicer profile or its Anycubic Cloud plugin is missing.
    exit /b 1
)
for %%I in ("%ORC_EXE%") do start "" /D "%%~dpI." "%ORC_EXE%" --datadir "%ORC_PROFILE%"
