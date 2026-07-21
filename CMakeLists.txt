cmake_minimum_required(VERSION 3.30)

project(
	lob
	VERSION 0.1.0
	DESCRIPTION "High frequency limit orderbook simulator"
	LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(MSVC)
	add_compile_options(
		/W4
		/permissive-
		/EHsc
		/utf-8
		/Zc:preprocessor
	)

	add_compile_definitions(
		NOMINMAX
		WIN32_LEAN_AND_MEAN
	)
else()
	add_compile_options(
		-Wall
		-Wextra
		-Wpedantic
		-Wconversion
		-Wshadow
	)
endif()

file(GLOB_RECURSE sources
  "${CMAKE_SOURCE_DIR}/src/*.cpp"
)

add_executable(lob ${sources})
