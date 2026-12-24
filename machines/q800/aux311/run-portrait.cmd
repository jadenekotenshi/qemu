@echo off
rem A/UX 3.1.1 as run.cmd starts it, on the Apple Portrait Display: an upright gray
rem monitor, 640x870 with 256 grays, with its own PRAM. See run-portrait.sh.
setlocal
set AUX_VIDEO=builtin
set AUX_SCREEN=640x870x8
set AUX_PRAM=pram-portrait.img
call "%~dp0run.cmd" %*
