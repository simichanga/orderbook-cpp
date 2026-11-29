@echo off
rem release build with clang (see CMakePresets.json for the other presets)
cmake --preset clang-release && cmake --build --preset clang-release
