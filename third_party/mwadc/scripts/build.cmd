@echo off
rem Build mwadc.exe and mwadc-utils.exe (release) into dist\.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0build.ps1" %*
