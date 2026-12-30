@echo off
rem NetBSD/atari 6.1.4 on the Atari TT030 with a Crazy Dots II colour card (2 MB): its
rem screen is a second window. Log in as root and type startcd2 for X on it, 1600 x 1200
rem in 256 colours. run.cmd starts the TT without the card. Other options go to QEMU.
call "%~dp0run.cmd" crazydots %*
