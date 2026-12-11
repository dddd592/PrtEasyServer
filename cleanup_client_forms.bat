@echo off
rem One-shot client forms cleanup launcher (double-click friendly).
rem The PowerShell script pauses for a key before exiting, so results stay visible.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0cleanup_client_forms.ps1"
