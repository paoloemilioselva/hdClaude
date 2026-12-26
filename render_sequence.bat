@ECHO OFF
SETLOCAL

REM Render frames of a stage with the settings of the gallery, and make an MP4 of
REM them; see scripts\render_sequence.py.

CALL "%~dp0setup_usd_env.bat"
IF ERRORLEVEL 1 EXIT /B %ERRORLEVEL%

python "%~dp0scripts\render_sequence.py" %*
EXIT /B %ERRORLEVEL%
