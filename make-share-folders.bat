@echo off
rem Makes clean folders and zips to send to people: RUM from VODKACLAUDE, and the official
rem version from VODKACLAUDEFPSPROFILE. They are written to dist\share in each of the two.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\make-share.ps1" %*
if errorlevel 1 echo. & echo It did not finish. The reason is above.
pause
