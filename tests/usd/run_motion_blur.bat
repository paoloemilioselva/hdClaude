@ECHO OFF
REM Runs motion_blur.py in the OpenUSD environment; ctest calls it.
REM Usage: run_motion_blur.bat <output directory>
SETLOCAL
CALL "%~dp0..\..\setup_usd_env.bat" >NUL || EXIT /B 1
python "%~dp0motion_blur.py" "%~1"
EXIT /B %ERRORLEVEL%
