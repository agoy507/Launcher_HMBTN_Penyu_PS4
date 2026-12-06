@echo off
title HMBTN PS4 OTA Downloader
python "%~dp0tools\hmbtn_updater.py"
if errorlevel 1 pause
