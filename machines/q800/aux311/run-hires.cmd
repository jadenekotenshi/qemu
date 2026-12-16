@echo off
rem A/UX 3.1.1 as run.cmd starts it, on LEMU's NuBus video card: 1600x1200 with millions
rem of colours, the only screen, with its own PRAM. AUX_W and AUX_H set another size.
rem See run-hires.sh.
setlocal
set AUX_PRAM=pram-hires.img
if not defined AUX_W set AUX_W=1600
if not defined AUX_H set AUX_H=1200
call "%~dp0run.cmd" -M q800,builtin-video=off -device nubus-lemufb,width=%AUX_W%,height=%AUX_H% %*
