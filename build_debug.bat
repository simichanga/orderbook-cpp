@echo off
rem debug build with clang (see CMakePresets.json for the other presets)
cmake --preset clang-debug && cmake --build --preset clang-debug
