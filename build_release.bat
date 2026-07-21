@echo off
setlocal

cmake -S . ^
	-B build/release
	-G Ninja ^
	-DCMAKE_BUILD_TYPE=Release

cmake --build build/release

endlocal
