# Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later

# Patch CommonLibF4 IDDB.cpp to validate Address Library file size and exact ID match across OG/NG/AE/VR,
# and generate lazy header overlays for unused OG-only globals so AE 1.11.240 loads cleanly.
find_package(Python3 REQUIRED COMPONENTS Interpreter)

file(READ "${CommonLibPath}/src/REL/IDDB.cpp" _op_iddb)
set(_op_old_check [=[
		bool failed = false;
		if (it == _id2offset.end()) {
			failed = true;
		} else if FALLOUT_REL_VR_CONSTEXPR (Module::IsVR()) {
			if (it->id != a_id) {
				failed = true;
			}
		}
]=])
string(FIND "${_op_iddb}" "${_op_old_check}" _op_check_pos)
if(_op_check_pos EQUAL -1)
    message(FATAL_ERROR "CommonLib IDDB bounds check changed; re-audit the AE patch")
endif()
string(REPLACE "${_op_old_check}"
    "\t\tconst bool failed = it == _id2offset.end() || it->id != a_id;\n"
    _op_iddb "${_op_iddb}")

set(_op_span "\t\t\t_id2offset = std::span{")
string(FIND "${_op_iddb}" "${_op_span}" _op_span_pos)
if(_op_span_pos EQUAL -1)
    message(FATAL_ERROR "CommonLib IDDB loader changed; re-audit the address library size check")
endif()
string(REPLACE "${_op_span}"
    "\t\t\tif (_mmap.size() < sizeof(std::uint64_t) ||\n\t\t\t    *reinterpret_cast<const std::uint64_t*>(_mmap.data()) != (_mmap.size() - 8) / 16 ||\n\t\t\t    (_mmap.size() - 8) % 16 != 0) {\n\t\t\t\tstl::report_and_fail(\"Invalid address library size\"sv);\n\t\t\t}\n\t\t\t_id2offset = std::span{"
    _op_iddb "${_op_iddb}")

set(_op_patched_iddb "${CMAKE_CURRENT_BINARY_DIR}/CommonLibAEIDDB.cpp")
file(WRITE "${_op_patched_iddb}" "${_op_iddb}")

get_target_property(_op_commonlib_sources CommonLibF4 SOURCES)
list(FILTER _op_commonlib_sources EXCLUDE REGEX "(^|/)REL/IDDB[.]cpp$")
set_property(TARGET CommonLibF4 PROPERTY SOURCES "${_op_commonlib_sources}")
target_sources(CommonLibF4 PRIVATE "${_op_patched_iddb}")

set(_op_overlay "${CMAKE_CURRENT_BINARY_DIR}/CommonLibAE/include")
execute_process(
    COMMAND "${Python3_EXECUTABLE}" -B "${ROOT_DIR}/tools/prepare_commonlib.py"
        "${CommonLibPath}/include" "${_op_overlay}"
    COMMAND_ERROR_IS_FATAL ANY
)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${ROOT_DIR}/tools/prepare_commonlib.py"
    "${CommonLibPath}/src/REL/IDDB.cpp"
    "${CommonLibPath}/include/RE/Bethesda/ImageSpaceEffect.h"
    "${CommonLibPath}/include/RE/Bethesda/PowerArmor.h"
    "${CommonLibPath}/include/RE/Bethesda/Utilities.h"
    "${CommonLibPath}/include/RE/Bethesda/Workshop.h"
    "${CommonLibPath}/include/RE/Bethesda/BSScript/Stack.h"
    "${CommonLibPath}/include/RE/Bethesda/BSScript/Object.h"
    "${CommonLibPath}/include/RE/Bethesda/BSScript/Array.h"
    "${CommonLibPath}/include/RE/Bethesda/BSScript/Struct.h"
    "${CommonLibPath}/include/RE/Bethesda/BSScript/Internal/VirtualMachine.h"
    "${CommonLibPath}/include/RE/Bethesda/MemoryManager.h")
target_include_directories(CommonLibF4 BEFORE PUBLIC "$<BUILD_INTERFACE:${_op_overlay}>")
