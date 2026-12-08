@ECHO OFF
REM Runs exr_textures.py in the OpenUSD environment; ctest calls it.
REM Usage: run_exr_textures.bat <output directory>
SETLOCAL
CALL "%~dp0..\..\setup_usd_env.bat" >NUL || EXIT /B 1
python "%~dp0exr_textures.py" "%~1"
EXIT /B %ERRORLEVEL%
