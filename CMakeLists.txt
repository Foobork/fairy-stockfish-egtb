cmake_minimum_required (VERSION 3.13.0)

# Target CPU, as ARCH of the Makefile: AVX2 (x86-64-avx2), BMI2 (x86-64-bmi2: AVX2 and the
# pext instruction, which is slow on AMD CPUs before Zen 3), AVX512 (x86-64-avx512, with pext)
# or native (this computer's CPU, not with MSVC); the executable's name ends with it
if (WIN32)
	set(default_arch "BMI2")
else()
	set(default_arch "native")
endif()
set(FAIRY_ARCH "${default_arch}" CACHE STRING "Target CPU: AVX2, BMI2, AVX512 or native")
set_property(CACHE FAIRY_ARCH PROPERTY STRINGS AVX2 BMI2 AVX512 native)
if(NOT FAIRY_ARCH MATCHES "^(AVX2|BMI2|AVX512|native)$")
	message(FATAL_ERROR "FAIRY_ARCH must be AVX2, BMI2, AVX512 or native, not '${FAIRY_ARCH}'")
endif()
message(STATUS "Target CPU: ${FAIRY_ARCH}")

if (WIN32)
	if(FAIRY_ARCH STREQUAL "native")
		message(FATAL_ERROR "FAIRY_ARCH=native needs GCC or Clang")
	elseif(FAIRY_ARCH STREQUAL "AVX512")
		set(ARCH_FLAGS "AVX512")
	else()
		set(ARCH_FLAGS "AVX2")
	endif()
else()
	if(FAIRY_ARCH STREQUAL "native")
		set(ARCH_FLAGS "native")
	elseif(FAIRY_ARCH STREQUAL "AVX512")
		set(ARCH_FLAGS "x86-64-v4")
	else()
		set(ARCH_FLAGS "x86-64-v3")
	endif()
endif()

set(IS_SOLVER OFF)

set(EGTB_VARIANT "ANTI" CACHE STRING "Variant: ANTI or ATOMIC")
set_property(CACHE EGTB_VARIANT PROPERTY STRINGS ANTI ATOMIC)
if(NOT EGTB_VARIANT MATCHES "^(ANTI|ATOMIC)$")
	message(FATAL_ERROR "EGTB_VARIANT must be ANTI or ATOMIC, not '${EGTB_VARIANT}'")
endif()
message(STATUS "EGTB variant: ${EGTB_VARIANT}")

# Key bits per TT entry (see tt.h): 16 (official SF, 5 entries per cluster), 32 or 48 (4 entries,
# the same size, so 48 checks the whole key), 64 (3 entries). More bits: fewer hash collisions,
# which can give wrong mate scores, but fewer entries in the same memory
set(TT_KEY_BITS "48" CACHE STRING "Key bits per TT entry: 16, 32, 48 or 64")
set_property(CACHE TT_KEY_BITS PROPERTY STRINGS 16 32 48 64)
if(NOT TT_KEY_BITS MATCHES "^(16|32|48|64)$")
	message(FATAL_ERROR "TT_KEY_BITS must be 16, 32, 48 or 64, not '${TT_KEY_BITS}'")
endif()
message(STATUS "TT key bits: ${TT_KEY_BITS}")

add_subdirectory(src/egtb/dictzip)

project(fairySF_egtb LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include_directories(
	src
)

set(APP_SRC
	src/benchmark.cpp
	src/bitbase.cpp
	src/bitboard.cpp
	src/endgame.cpp
	src/evaluate.cpp
	src/main.cpp
	src/material.cpp
	src/misc.cpp
	src/movegen.cpp
	src/movepick.cpp
	src/pawns.cpp
	src/position.cpp
	src/prove.cpp
	src/psqt.cpp
	src/search.cpp
	src/thread.cpp
	src/timeman.cpp
	src/tt.cpp
	src/uci.cpp
	src/ucioption.cpp
	src/tune.cpp
	src/syzygy/tbprobe.cpp
	src/nnue/evaluate_nnue.cpp
	src/nnue/features/half_ka_v2.cpp
	src/partner.cpp
	src/parser.cpp
	src/piece.cpp
	src/variant.cpp
	src/xboard.cpp
	src/nnue/features/half_ka_v2_variants.cpp
)

set(EGTB_SRC 
	src/egtb/atomic_atbd.cpp
	src/egtb/atomic_atbd.h
	src/egtb/elements.cpp
	src/egtb/elements.h
	src/egtb/tb_reader.cpp
	src/egtb/tb_reader.h
	src/egtb/tb_idx.cpp
	src/egtb/tb_idx.h
)
SOURCE_GROUP ("EGTB" FILES ${EGTB_SRC})

add_executable(${PROJECT_NAME}
	${APP_SRC}
	${EGTB_SRC}
)

target_compile_definitions(${PROJECT_NAME}
	PRIVATE USE_POPCNT
	PRIVATE USE_FAIRY_SF
	PRIVATE ${EGTB_VARIANT}
	PRIVATE NNUE_EMBEDDING_OFF
	PRIVATE UCI_INFO_OUTPUT
	PRIVATE TT_KEY_BITS=${TT_KEY_BITS}
)
if(IS_SOLVER)
	target_compile_definitions(${PROJECT_NAME}
		PRIVATE IS_SOLVER
	)
endif()

if (WIN32)
	target_compile_options(${PROJECT_NAME} PRIVATE "-arch:${ARCH_FLAGS}")
else()
	target_compile_options(${PROJECT_NAME} PRIVATE "-march=${ARCH_FLAGS}")
endif()

if(WIN32)
	target_compile_definitions(${PROJECT_NAME}
		PRIVATE USE_AVX2 USE_SSE41 USE_SSSE3 USE_SSE2
	)
	if(FAIRY_ARCH STREQUAL "AVX512")
		target_compile_definitions(${PROJECT_NAME}
			PRIVATE USE_AVX512
		)
	endif()
else()
	include(CheckCXXSourceCompiles)
	set(CMAKE_REQUIRED_FLAGS "-march=${ARCH_FLAGS}")
	foreach(simd AVX512BW AVX2 SSE4_1 SSSE3 SSE2 BMI2)
		unset(HAS_${simd} CACHE) # checked again if FAIRY_ARCH changes
		check_cxx_source_compiles("#ifndef __${simd}__\n#error\n#endif\nint main() { return 0; }" HAS_${simd})
	endforeach()
	unset(CMAKE_REQUIRED_FLAGS)
	if(HAS_AVX512BW)
		target_compile_definitions(${PROJECT_NAME} PRIVATE USE_AVX512)
	endif()
	if(HAS_AVX2)
		target_compile_definitions(${PROJECT_NAME} PRIVATE USE_AVX2)
	endif()
	if(HAS_SSE4_1)
		target_compile_definitions(${PROJECT_NAME} PRIVATE USE_SSE41)
	endif()
	if(HAS_SSSE3)
		target_compile_definitions(${PROJECT_NAME} PRIVATE USE_SSSE3)
	endif()
	if(HAS_SSE2)
		target_compile_definitions(${PROJECT_NAME} PRIVATE USE_SSE2)
	endif()
endif()
# x86-64-v3 has BMI2 too: pext only for BMI2 and AVX512 (and for native if the CPU has it)
if(FAIRY_ARCH MATCHES "^(BMI2|AVX512)$" OR (FAIRY_ARCH STREQUAL "native" AND HAS_BMI2))
	target_compile_definitions(${PROJECT_NAME} PRIVATE USE_PEXT)
endif()

if (WIN32)
	target_link_libraries(${PROJECT_NAME}
		dictzip # with zlib-ng (linked by dictzip)
	)
else()
	target_compile_definitions(${PROJECT_NAME}
		PRIVATE NDEBUG
	)
	find_package(Threads REQUIRED)
	target_link_libraries(${PROJECT_NAME}
		dictzip # with zlib-ng (linked by dictzip)
		Threads::Threads
		-lstdc++fs
	)
endif()

if(FAIRY_ARCH STREQUAL "native")
	set(suff_arch "")
else()
	string(TOLOWER ${FAIRY_ARCH} suff_arch)
	set(suff_arch "_${suff_arch}")
endif()

if(IS_SOLVER)
	set(suff_solver "")
else()
	set(suff_solver "_li")
endif()

if(EGTB_VARIANT STREQUAL "ATOMIC")
	set(suff_variant "_atomic")
else()
	set(suff_variant "_antichess")
endif()

set_target_properties(${PROJECT_NAME} PROPERTIES
	OUTPUT_NAME "${PROJECT_NAME}${suff_variant}${suff_arch}${suff_solver}"
)

if (WIN32)
	target_compile_options(${PROJECT_NAME}
		PRIVATE "/Ox"
		PRIVATE "/GL"
	)
else()
	target_compile_options(${PROJECT_NAME}
		PRIVATE "-Ofast"
		PRIVATE "-flto"
	)
endif()
