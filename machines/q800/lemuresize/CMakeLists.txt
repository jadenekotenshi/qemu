cmake_minimum_required(VERSION 3.10)
project(LemuResize C)
# Mac OS: a background-only program ('appe') in the Extensions folder.
# A/UX starts only applications ('APPL'), from Startup Items.
add_application(LemuResize lemuresize.c lemuresize.r TYPE "appe" CREATOR "LMRZ")
add_application(LemuResizeAUX lemuresize.c lemuresize.r TYPE "APPL" CREATOR "LMRZ")
foreach(t LemuResize LemuResizeAUX)
	set_target_properties(${t} PROPERTIES COMPILE_OPTIONS -ffunction-sections)
	set_target_properties(${t} PROPERTIES LINK_FLAGS "-Wl,-gc-sections")
endforeach()
