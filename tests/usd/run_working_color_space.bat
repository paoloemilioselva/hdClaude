@ECHO OFF
REM Runs working_color_space.py in the OpenUSD environment; ctest calls it.
REM Usage: run_working_color_space.bat <output directory>
SETLOCAL
CALL "%~dp0..\..\setup_usd_env.bat" >NUL || EXIT /B 1
python "%~dp0working_color_space.py" "%~1"
EXIT /B %ERRORLEVEL%
