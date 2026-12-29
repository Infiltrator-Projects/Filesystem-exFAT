cmake_minimum_required(VERSION 3.20)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" FILESYSTEM_VERSION LIMIT_COUNT 1)
project(FilesystemExFATLinux VERSION ${FILESYSTEM_VERSION} LANGUAGES C CXX)
include(CTest)
include(FetchContent)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(INFILTRATR_COMMON_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(INFILTRATR_COMMON_BUILD_SHARED OFF CACHE BOOL "" FORCE)
# Reuse the pinned checkout populated by the Make and native-installer entry
# points. Bare GitHub source archives can also configure directly via FetchContent.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/infiltratr-common/CMakeLists.txt" AND
   NOT FETCHCONTENT_SOURCE_DIR_INFILTRATR_COMMON)
 execute_process(COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/standalone/prepare-common.sh"
                 RESULT_VARIABLE common_status)
 if(NOT common_status EQUAL 0)
  message(FATAL_ERROR "The Common dependency did not match its source pin")
 endif()
 set(FETCHCONTENT_SOURCE_DIR_INFILTRATR_COMMON "${CMAKE_CURRENT_SOURCE_DIR}/src/infiltratr-common")
endif()
FetchContent_Declare(infiltratr_common
 GIT_REPOSITORY https://github.com/Infiltrator-Projects/Libraries.git
 GIT_TAG b30c84e3544629a14b84e9af04d61aa3161ee340)
FetchContent_MakeAvailable(infiltratr_common)
# Common supplies link-time code, not independent exFAT package payloads.
# Installing the Common directory would leak unrelated headers, archives,
# CMake metadata and shared assets into direct filesystem installations.
set_property(DIRECTORY "${infiltratr_common_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
set(EX_SRC "${CMAKE_CURRENT_SOURCE_DIR}/native/defrag")
set(FATFS "${CMAKE_CURRENT_SOURCE_DIR}/native/portable/fatfs")
set(EXAPI "${CMAKE_CURRENT_SOURCE_DIR}/native/filesystems/exfat/module")
# Build a freestanding, no-import executable of the SAME exFAT engine,
# then embed that exact ELF in the hosted package carrier.
# Common V2 is the ONLY shipped filesystem runtime.
# Retain source-owned historical defrag workers under native/defrag for
# separate migration and regression; their V1 host service tables and POSIX
# device/journal dependencies are not linked into exFAT.so or its DEB/RUN.
# The exposed V2 CORE and VOLUME operations are implemented by FatFs.
add_library(exfat-unified SHARED
 "${EXAPI}/exfat_module.c" module/exfat_common.c
 "${FATFS}/ff.c" "${FATFS}/ffunicode.c")
target_include_directories(exfat-unified PRIVATE
 "${EX_SRC}" "${FATFS}" "${EXAPI}" "${CMAKE_CURRENT_SOURCE_DIR}/compat"
 "${infiltratr_common_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_definitions(exfat-unified PRIVATE
 _GNU_SOURCE _FILE_OFFSET_BITS=64 IFS_FATFS_ONLY=64)
target_compile_options(exfat-unified PRIVATE
 -Wall -Wextra -Wpedantic -Werror -fvisibility=hidden)
target_link_options(exfat-unified PRIVATE -Wl,-z,defs
  "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/module/v2-only.map")
set_property(TARGET exfat-unified APPEND PROPERTY LINK_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/module/v2-only.map")
# One standalone Common V2 ELF. Boot supplies a read-only host at run time.
target_sources(exfat-unified PRIVATE module/standalone.c)
set_source_files_properties(module/standalone.c PROPERTIES COMPILE_OPTIONS "-fno-lto")
set_target_properties(exfat-unified PROPERTIES NO_SONAME TRUE)
target_include_directories(exfat-unified PRIVATE "${infiltratr_common_SOURCE_DIR}/include")
target_compile_options(exfat-unified PRIVATE -ffunction-sections -fdata-sections -fvisibility=hidden
  -ffreestanding -fno-builtin -fno-stack-protector -fno-tree-loop-distribute-patterns -mno-red-zone -mgeneral-regs-only -fcf-protection=none -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)
# GCC training and sanitizer runs use compiler instrumentation. Never install
# those temporary objects. The final profile-use build must pass the ELF audit.
if("${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_RELEASE} ${CMAKE_SHARED_LINKER_FLAGS}" MATCHES "-f(profile-generate|sanitize)")
  set(IFS_TEST_INSTRUMENTED TRUE)
  target_link_options(exfat-unified PRIVATE -Wl,-Bsymbolic)
  install(CODE [[message(FATAL_ERROR "Instrumented test output cannot be installed")]])
else()
  target_link_options(exfat-unified PRIVATE
    -ffreestanding -fno-builtin -fno-stack-protector -fno-tree-loop-distribute-patterns -mno-red-zone -mgeneral-regs-only -fcf-protection=none -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0
    -nostdlib -Wl,-Bsymbolic,-z,defs,-z,noexecstack,-z,relro,-z,now,-z,nopack-relative-relocs,-z,max-page-size=4096 -Wl,--gc-sections)
  add_custom_command(TARGET exfat-unified POST_BUILD
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/check-single-driver.sh" "$<TARGET_FILE:exfat-unified>"
    VERBATIM)
endif()
set_target_properties(exfat-unified PROPERTIES PREFIX "" OUTPUT_NAME "exFAT" SUFFIX ".so")
if(BUILD_TESTING)
 add_executable(exfat-unified-contract tests/test_unified_module.c)
 target_include_directories(exfat-unified-contract PRIVATE
  "${infiltratr_common_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/compat" "${EXAPI}" "${FATFS}")
 target_link_libraries(exfat-unified-contract PRIVATE exfat-unified)
 add_test(NAME exfat-unified-module COMMAND exfat-unified-contract)
 add_test(NAME exfat-v2-only-public-exports
   COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_v2_exports.sh"
     "$<TARGET_FILE:exfat-unified>")
endif()
# Generate the manual from the same editable source used by the DEB and RUN.
set(EXFAT_GENERATED_MANUAL "${CMAKE_CURRENT_BINARY_DIR}/Filesystem-exFAT.pdf")
add_executable(exfat-manual-compiler EXCLUDE_FROM_ALL standalone/manual.cpp)
set_target_properties(exfat-manual-compiler PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_custom_command(
 OUTPUT "${EXFAT_GENERATED_MANUAL}"
 COMMAND $<TARGET_FILE:exfat-manual-compiler>
         "${CMAKE_CURRENT_SOURCE_DIR}/docs/exFAT.pdfstreams"
         "${EXFAT_GENERATED_MANUAL}" "${PROJECT_VERSION}"
 DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION"
         "${CMAKE_CURRENT_SOURCE_DIR}/docs/exFAT.pdfstreams"
         exfat-manual-compiler
 COMMENT "Generate current independent exFAT filesystem manual"
 VERBATIM)
add_custom_target(exfat-manual ALL DEPENDS "${EXFAT_GENERATED_MANUAL}")
install(TARGETS exfat-unified LIBRARY DESTINATION /System/Filesystems)
install(FILES "${EXFAT_GENERATED_MANUAL}"
        DESTINATION /System/Resources/Documentation)
