@ECHO OFF
REM Runs image_diff.py in the OpenUSD environment; ctest calls it.
REM Usage: run_image_diff.bat <output directory>
SETLOCAL
CALL "%~dp0..\..\setup_usd_env.bat" >NUL || EXIT /B 1
python "%~dp0image_diff.py" "%~1"
EXIT /B %ERRORLEVEL%
