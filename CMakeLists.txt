cmake_minimum_required(VERSION 3.13 FATAL_ERROR)

if(NOT TARGET score_lib_base)
  include(ScoreExternalAddon)
endif()

if(NOT TARGET score_plugin_avnd)
  return()
endif()

if(EMSCRIPTEN OR MSVC)
    return()
endif()

if (NOT has_std_2b_flag)
 message(" -- HDF5 plugin requires C++23")
 return()
endif()

project(score_addon_datareader LANGUAGES CXX)
score_common_setup()

block()
  if(NOT OSSIA_USE_SYSTEM_LIBRARIES)
    set(HDF5_IS_PARALLEL 0)
    set(HDF5_ENABLE_NONSTANDARD_FEATURES 0)
    set(HDF5_EXTERNALLY_CONFIGURED 1)
    set(HDF5_INSTALL_NO_DEVELOPMENT 1)
    set(HDF5_ENABLE_EMBEDDED_LIBINFO 0)
    set(HDF5_NO_PACKAGES 1)
    set(HDF5_BUILD_TOOLS 0)
    set(HDF5_BUILD_TESTS 0)
    set(HDF5_BUILD_UTILS 0)
    set(HDF5_BUILD_EXAMPLES 0)
    set(HDF5_BUILD_STATIC_TOOLS 0)
#    set(HDF5_USE_ZLIB_NG 1)
    set(HDF5_USE_ZLIB_STATIC 0)
    set(HDF5_BUILD_PARALLEL_TOOLS 0)
    set(HDF5_ENABLE_PARALLEL 0)
    set(HDF5_ENABLE_THREADSAFE 1)
    set(ZLIB_USE_LOCALCONTENT 1)
    set(HDF5_ALLOW_EXTERNAL_SUPPORT NO)
    set(HDF5_BUILD_HL_LIB NO)
    # This file builds two plug-ins, and both need HDF5. Linked statically,
    # each carries its own copy: with dynamic plug-ins, a process that loads
    # both then has two HDF5 runtimes (library state, open-file tables, filter
    # registry) whose globals interpose on each other -- an ODR violation that
    # AddressSanitizer aborts on at load time. Build it once, shared, there.
    if(SCORE_DYNAMIC_PLUGINS)
      set(BUILD_SHARED_LIBS 1)
      set(BUILD_STATIC_LIBS 0)
    else()
      set(BUILD_SHARED_LIBS 0)
      set(BUILD_STATIC_LIBS 1)
    endif()
    if(WIN32)
        set(H5_HAVE_VASPRINTF 0 CACHE "" INTERNAL)
    endif()

    # Deflate: the compression of most NetCDF-4 variables and of many HDF5
    # datasets. Without it a compressed dataset is listed, then fails to read.
    # score's zlib (zlib-ng, its symbols prefixed and hidden) when score has
    # one, else one found on the system or in the SDK. Never downloaded.
    if(NOT TARGET score_zlib AND EXISTS "${SCORE_ROOT_SOURCE_DIR}/3rdparty/zlib.cmake")
      include("${SCORE_ROOT_SOURCE_DIR}/3rdparty/zlib.cmake")
    endif()
    if(TARGET score_zlib)
      set(HDF5_ENABLE_ZLIB_SUPPORT 1)
      # zlib is configured here: HDF5 links what LINK_COMP_LIBS names
      set(H5_ZLIB_HEADER "zlib.h")
      set(LINK_COMP_LIBS score_zlib)
    else()
      find_package(ZLIB QUIET)
      if(ZLIB_FOUND)
        set(HDF5_ENABLE_ZLIB_SUPPORT 1)
      else()
        message(WARNING "HDF5: no zlib, compressed datasets will not be read")
      endif()
    endif()
    add_subdirectory(3rdparty/hdf5)
  endif()

  block()
    set(HIGHFIVE_EXAMPLES 0)
    set(HIGHFIVE_UNIT_TESTS 0)
    set(HIGHFIVE_BUILD_DOCS 0)

    if( OSSIA_USE_SYSTEM_LIBRARIES)
      set(HIGHFIVE_FIND_HDF5 1)
    else()
      set(HDF5_IS_PARALLEL 0)
      set(HIGHFIVE_FIND_HDF5 0)
    endif()
    add_subdirectory(3rdparty/HighFive)
  endblock()
endblock()

if(TARGET hdf5-shared)
  set(ossia_hdf5_lib hdf5-shared)
elseif(TARGET hdf5-static)
  set(ossia_hdf5_lib hdf5-static)
elseif(TARGET hdf5::hdf5)
  set(ossia_hdf5_lib hdf5::hdf5)
endif()

# The lock that keeps a non thread-safe HDF5 to one thread at a time is
# process-wide: one copy for both plug-ins below, thus a shared library with
# dynamic plug-ins.
if(SCORE_DYNAMIC_PLUGINS)
  add_library(score_lib_hdf5 SHARED)
else()
  add_library(score_lib_hdf5 STATIC)
endif()
target_sources(score_lib_hdf5 PRIVATE
    DataReader/HDF5Serial.hpp
    DataReader/HDF5Serial.cpp
)
# With system libraries HDF5 is found inside HighFive's folder: its targets
# come through HighFive's, and ossia_hdf5_lib is empty
target_link_libraries(score_lib_hdf5 PUBLIC HighFive::HighFive ${ossia_hdf5_lib})
target_include_directories(score_lib_hdf5 PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>"
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>")
# Neither Qt nor score: not score's precompiled header either
set_target_properties(score_lib_hdf5 PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  SCORE_CUSTOM_PCH 1)
if(COMMAND setup_score_library)
  setup_score_library(score_lib_hdf5)
else()
  include(GenerateExportHeader)
  generate_export_header(score_lib_hdf5)
endif()

# The readers of .xlsx / .xlsm workbooks and HDF5 files for the Dataset
# process: a file dropped on the timeline becomes a Dataset.
if(TARGET score_plugin_dataset)
  add_library(score_addon_datareader
      DataReader/HDF5ChunkCache.hpp
      DataReader/HDF5Parts.hpp
      DataReader/HDF5Walk.hpp
      DataReader/HDF5Reader.hpp
      DataReader/HDF5Reader.cpp
      DataReader/NetCDFReader.hpp
      DataReader/NetCDFReader.cpp
      DataReader/XLSXReader.hpp
      DataReader/XLSXReader.cpp

      score_addon_datareader.cpp
      score_addon_datareader.hpp
  )

  score_optimize_in_debug_mode(score_addon_datareader)

  target_link_libraries(score_addon_datareader PUBLIC
      score_plugin_dataset
      score_lib_hdf5
      ${ossia_hdf5_lib}
      HighFive::HighFive
  )

  setup_score_plugin(score_addon_datareader)
endif()

if(COMMAND score_register_license)
  score_register_license(HDF5 URL "https://www.hdfgroup.org" FILES "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/hdf5/LICENSE")
  score_register_license(HighFive URL "https://github.com/highfive-devs/highfive" FILES "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/HighFive/LICENSE")
endif()

add_library(score_addon_hdf5
    DataReader/HDF5ChunkCache.hpp
    DataReader/HDF5Ports.hpp
    DataReader/HDF5Ports.cpp
)
avnd_score_plugin_init(
  BASE_TARGET score_addon_hdf5
)

avnd_score_plugin_add(
  BASE_TARGET score_addon_hdf5
  SOURCES
    DataReader/HDF5DataReader.hpp
    DataReader/HDF5DataReader.cpp
  TARGET HDF5_Reader1D
  MAIN_CLASS HDF5_Reader1D
  NAMESPACE DataReader
)

avnd_score_plugin_add(
  BASE_TARGET score_addon_hdf5
  SOURCES
    DataReader/HDF5Texture.hpp
    DataReader/HDF5Texture.cpp
  TARGET HDF5_TextureReader
  MAIN_CLASS HDF5_TextureReader
  NAMESPACE DataReader
)

avnd_score_plugin_add(
  BASE_TARGET score_addon_hdf5
  SOURCES
    DataReader/HDF5Audio.hpp
    DataReader/HDF5Audio.cpp
  TARGET HDF5_AudioReader
  MAIN_CLASS HDF5_AudioReader
  NAMESPACE DataReader
)


target_link_libraries(score_addon_hdf5 PUBLIC
    score_lib_hdf5
    HighFive::HighFive
    ${ossia_hdf5_lib}
)

# The audio reader resamples with r8brain, which libossia vendors. Inside
# score's tree it is the r8brain target; out of the tree, its static members
# (r8bbase.cpp) are built into the plug-in: from score's sources for a developer
# build, from the copy the SDK ships for an SDK build.
# Its filter caches are globals: exported, they would be the same as those of
# another plug-in that links its own r8brain (score_plugin_gfx), and be
# destroyed once per plug-in at exit. They stay local to this one.
if(TARGET r8brain)
  target_link_libraries(score_addon_hdf5 PRIVATE "$<BUILD_INTERFACE:r8brain>")
  if(UNIX AND NOT APPLE)
    get_target_property(_r8b_type r8brain TYPE)
    if(_r8b_type STREQUAL "STATIC_LIBRARY")
      target_link_options(score_addon_hdf5 PRIVATE "LINKER:--exclude-libs,libr8brain.a")
    endif()
  endif()
else()
  if(EXISTS "${SCORE_SDK}")
    set(HDF5_R8BRAIN_DIR "${SCORE_SDK}/include/r8brain-free-src")
  else()
    set(HDF5_R8BRAIN_DIR "${OSSIA_3RDPARTY_FOLDER}/r8brain-free-src")
  endif()
  if(NOT EXISTS "${HDF5_R8BRAIN_DIR}/r8bbase.cpp")
    message(FATAL_ERROR
      "r8brain was not found in '${HDF5_R8BRAIN_DIR}': the HDF5 audio reader "
      "needs an SDK of a score that ships it, or score's sources.")
  endif()
  set_source_files_properties("${HDF5_R8BRAIN_DIR}/r8bbase.cpp"
    PROPERTIES
      SKIP_UNITY_BUILD_INCLUSION ON
      COMPILE_OPTIONS "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-w;-fvisibility=hidden>"
  )
  target_sources(score_addon_hdf5 PRIVATE "${HDF5_R8BRAIN_DIR}/r8bbase.cpp")
  target_include_directories(score_addon_hdf5 SYSTEM PRIVATE "${HDF5_R8BRAIN_DIR}")
endif()
avnd_score_plugin_finalize(
  BASE_TARGET score_addon_hdf5
  PLUGIN_VERSION 1
  PLUGIN_UUID "81d2b26d-e225-4a22-ad49-57d65b47b124"
)

if(SCORE_TESTING AND COMMAND score_add_test AND TARGET score_addon_datareader)
  # The Dataset reader on datasets of one and two dimensions and on files it
  # cannot read.
  score_add_test(score_addon_hdf5_reader_test
    SOURCES
      tests/HDF5ReaderTest.cpp
      DataReader/HDF5Reader.cpp
    PLUGINS
      score_plugin_dataset
      score_lib_hdf5
    LIBS
      HighFive::HighFive
      ${ossia_hdf5_lib})
  target_include_directories(score_addon_hdf5_reader_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_definitions(score_addon_hdf5_reader_test PRIVATE
    NETCDF_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")

  # The NetCDF-4 reader on files written by the netCDF library: coordinates,
  # CF attributes and time units, NetCDF-3 and damaged files refused.
  score_add_test(score_addon_netcdf_reader_test
    SOURCES
      tests/NetCDFReaderTest.cpp
      DataReader/NetCDFReader.cpp
    PLUGINS
      score_plugin_dataset
      score_lib_hdf5
    LIBS
      HighFive::HighFive
      ${ossia_hdf5_lib})
  target_include_directories(score_addon_netcdf_reader_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_definitions(score_addon_netcdf_reader_test PRIVATE
    NETCDF_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")

  # HDF5 datasets and NetCDF variables over the memory budget: indexed, then
  # played from the file by blocks of rows through the Dataset node. Large
  # files are written in the build tree and removed after.
  score_add_test(score_addon_hdf5_stream_test
    SOURCES
      tests/HDF5StreamTest.cpp
      DataReader/HDF5Reader.cpp
      DataReader/NetCDFReader.cpp
    PLUGINS
      score_plugin_dataset
      score_lib_hdf5
    LIBS
      HighFive::HighFive
      ${ossia_hdf5_lib})
  target_include_directories(score_addon_hdf5_stream_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${SCORE_ROOT_SOURCE_DIR}/src/plugins/score-plugin-dataset/tests"
    "${SCORE_ROOT_SOURCE_DIR}/tests/unit")
  target_compile_definitions(score_addon_hdf5_stream_test PRIVATE
    NETCDF_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/data"
    HDF5_STREAM_SCRATCH="${CMAKE_CURRENT_BINARY_DIR}")
  if(TEST score_addon_hdf5_stream_test)
    set_tests_properties(score_addon_hdf5_stream_test PROPERTIES TIMEOUT 600)
  endif()

  # The Dataset reader on several files from several threads at once, as the
  # task pool runs it: on the add-on's HDF5 with the path of an HDF5 that is
  # not thread-safe forced...
  score_add_test(score_addon_hdf5_concurrency_test
    SOURCES
      tests/HDF5ConcurrencyTest.cpp
      DataReader/HDF5Reader.cpp
      DataReader/HDF5Serial.cpp
    PLUGINS
      score_plugin_dataset
    LIBS
      HighFive::HighFive
      ${ossia_hdf5_lib})
  target_compile_definitions(score_addon_hdf5_concurrency_test PRIVATE
    SCORE_HDF5_FORCE_SERIAL SCORE_LIB_HDF5_STATIC_DEFINE)
  target_include_directories(score_addon_hdf5_concurrency_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}")

  # ... and on a system HDF5 that is not thread-safe when there is one: what a
  # build with OSSIA_USE_SYSTEM_LIBRARIES gets on most systems.
  if(NOT OSSIA_USE_SYSTEM_LIBRARIES AND NOT WIN32)
    find_path(SCORE_HDF5_SYSTEM_INCLUDE_DIR H5pubconf.h PATH_SUFFIXES hdf5/serial)
    find_library(SCORE_HDF5_SYSTEM_LIBRARY NAMES hdf5_serial hdf5)
    mark_as_advanced(SCORE_HDF5_SYSTEM_INCLUDE_DIR SCORE_HDF5_SYSTEM_LIBRARY)
    if(SCORE_HDF5_SYSTEM_INCLUDE_DIR AND SCORE_HDF5_SYSTEM_LIBRARY)
      file(STRINGS "${SCORE_HDF5_SYSTEM_INCLUDE_DIR}/H5pubconf.h" _h5_threadsafe
        REGEX "^#[ \t]*define[ \t]+H5_HAVE_THREADSAFE")
      if(NOT _h5_threadsafe)
        score_add_test(score_addon_hdf5_system_concurrency_test
          SOURCES
            tests/HDF5ConcurrencyTest.cpp
            DataReader/HDF5Reader.cpp
            DataReader/HDF5Serial.cpp
          PLUGINS
            score_plugin_dataset
          LIBS
            HighFive::Include
            "${SCORE_HDF5_SYSTEM_LIBRARY}")
        target_compile_definitions(score_addon_hdf5_system_concurrency_test PRIVATE
          SCORE_LIB_HDF5_STATIC_DEFINE)
        target_include_directories(score_addon_hdf5_system_concurrency_test PRIVATE
          "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}")
        if(NOT SCORE_HDF5_SYSTEM_INCLUDE_DIR IN_LIST CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES)
          target_include_directories(score_addon_hdf5_system_concurrency_test BEFORE PRIVATE
            "${SCORE_HDF5_SYSTEM_INCLUDE_DIR}")
        endif()
      endif()
    endif()
  endif()

  # The .xlsx reader on workbooks the test writes: sheet listing, cell types,
  # gaps, header and skipped rows, namespace prefixes and damaged files.
  score_add_test(score_addon_xlsx_reader_test
    SOURCES
      tests/XLSXReaderTest.cpp
      DataReader/XLSXReader.cpp
    PLUGINS
      score_plugin_dataset)
  target_include_directories(score_addon_xlsx_reader_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

  # The HDF5 objects with their worker run by the test, in the order it
  # chooses. Their sources are built into the test with UBSan's pointer and
  # float-to-integer checks trapping, where the compiler has them: no runtime
  # library is needed, undefined arithmetic ends the test.
  score_add_test(score_addon_hdf5_objects_test
    SOURCES
      tests/HDF5ObjectsTest.cpp
      DataReader/HDF5Ports.cpp
      DataReader/HDF5Audio.cpp
      DataReader/HDF5Texture.cpp
    PLUGINS
      score_plugin_avnd
      score_lib_hdf5
    LIBS
      HighFive::HighFive
      ${ossia_hdf5_lib})
  target_include_directories(score_addon_hdf5_objects_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}"
    "${SCORE_ROOT_SOURCE_DIR}/3rdparty/avendish/include")
  target_compile_definitions(score_addon_hdf5_objects_test PRIVATE
    SCORE_ADDON_HDF5_STATIC_DEFINE)
  if(TARGET r8brain)
    target_link_libraries(score_addon_hdf5_objects_test PRIVATE r8brain)
  else()
    target_sources(score_addon_hdf5_objects_test PRIVATE "${HDF5_R8BRAIN_DIR}/r8bbase.cpp")
    target_include_directories(score_addon_hdf5_objects_test SYSTEM PRIVATE "${HDF5_R8BRAIN_DIR}")
  endif()
  include(CheckCXXSourceCompiles)
  set(CMAKE_REQUIRED_FLAGS
    "-fsanitize=pointer-overflow,float-cast-overflow -fsanitize-trap=pointer-overflow,float-cast-overflow")
  check_cxx_source_compiles("int main() { return 0; }" SCORE_HDF5_UBSAN_TRAP)
  unset(CMAKE_REQUIRED_FLAGS)
  if(SCORE_HDF5_UBSAN_TRAP)
    set(_ubsan_trap
      -fsanitize=pointer-overflow,float-cast-overflow
      -fsanitize-trap=pointer-overflow,float-cast-overflow)
    target_compile_options(score_addon_hdf5_objects_test PRIVATE ${_ubsan_trap})
    target_link_options(score_addon_hdf5_objects_test PRIVATE ${_ubsan_trap})
  endif()

  # .csv, .xlsx and .h5 dropped through score's drop handlers, with this
  # add-on loaded as a plug-in from <build>/plugins: needs the dynamic plug-ins.
  if(NOT SCORE_STATIC_PLUGINS)
    score_add_test(score_addon_xlsx_drop_test
      APP
      SOURCES
        tests/XLSXDropTest.cpp
      PLUGINS
        score_lib_process score_plugin_scenario score_plugin_dataset
      LIBS
        HighFive::HighFive
        ${ossia_hdf5_lib})
    target_include_directories(score_addon_xlsx_drop_test PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}" "${SCORE_ROOT_SOURCE_DIR}/tests/fixtures")
    target_compile_definitions(score_addon_xlsx_drop_test PRIVATE
      NETCDF_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    add_dependencies(score_addon_xlsx_drop_test score_addon_datareader)

    # The HDF5 processes through score's avnd binding, with this add-on loaded
    # as a plug-in: what the execution thread does once a dataset is loaded.
    score_add_test(score_addon_hdf5_exec_test
      APP
      SOURCES
        tests/HDF5ExecTest.cpp
      PLUGINS
        score_lib_process score_plugin_scenario score_plugin_engine
        score_plugin_dataflow score_plugin_avnd score_addon_hdf5
      LIBS
        HighFive::HighFive
        ${ossia_hdf5_lib}
        ${CMAKE_DL_LIBS})
    target_include_directories(score_addon_hdf5_exec_test PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}"
      "${SCORE_ROOT_SOURCE_DIR}/tests/fixtures"
      "${SCORE_ROOT_SOURCE_DIR}/tests/unit"
      "${SCORE_ROOT_SOURCE_DIR}/3rdparty/avendish/include")
    # The HDF5 entry points it counts are interposed from the executable.
    set_target_properties(score_addon_hdf5_exec_test PROPERTIES ENABLE_EXPORTS ON)
  endif()
endif()
