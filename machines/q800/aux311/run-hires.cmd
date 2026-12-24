@echo off
rem A/UX 3.1.1 as run.cmd starts it, on LEMU's NuBus video card at 1600x1200 with millions
rem of colours, with its own PRAM. AUX_W and AUX_H set another size. See run-hires.sh.
setlocal
set AUX_PRAM=pram-hires.img
if not defined AUX_W set AUX_W=1600
if not defined AUX_H set AUX_H=1200
call "%~dp0run.cmd" %*
