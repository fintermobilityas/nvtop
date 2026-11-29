# SPDX-License-Identifier: GPL-3.0-or-later
# Qualcomm's monitor API and protocol implementation are supplied by libQAic.
# Keep the SDK external; do not copy its proprietary headers into nvtop.
include(FindPackageHandleStandardArgs)
include(CMakePushCheckState)
include(CheckCXXSourceCompiles)

set(QMonitor_ROOT "" CACHE PATH "Qualcomm Cloud AI SDK installation root")
set(_QMonitor_roots ${QMonitor_ROOT} $ENV{QMonitor_ROOT} /opt/qti-aic)
find_path(QMonitor_INCLUDE_DIR QAicApi.h
  HINTS ${_QMonitor_roots} PATH_SUFFIXES dev/inc include)
find_path(QMonitor_PROTOCOL_INCLUDE_DIR QAicMonitor.pb.h
  HINTS ${_QMonitor_roots} ${QMonitor_INCLUDE_DIR} PATH_SUFFIXES dev/inc include)
find_library(QMonitor_LIBRARY NAMES QAic
  HINTS ${_QMonitor_roots}
  PATH_SUFFIXES dev/lib/${CMAKE_SYSTEM_PROCESSOR} dev/lib/${CMAKE_LIBRARY_ARCHITECTURE} lib lib64)
find_package(Protobuf QUIET)
find_package(Threads QUIET)

# Recheck when the SDK or dependency paths change, including cached paths.
unset(QMonitor_API_USABLE CACHE)
if(QMonitor_INCLUDE_DIR AND QMonitor_PROTOCOL_INCLUDE_DIR AND QMonitor_LIBRARY AND
   Protobuf_FOUND AND Threads_FOUND)
  cmake_push_check_state(RESET)
  set(CMAKE_REQUIRED_INCLUDES ${QMonitor_PROTOCOL_INCLUDE_DIR} ${QMonitor_INCLUDE_DIR}
    ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src/qmonitor)
  set(CMAKE_REQUIRED_LIBRARIES ${QMonitor_LIBRARY} protobuf::libprotobuf Threads::Threads)
  # Compile and link the actual bridge so an unsupported SDK selects fallback
  # at configure time instead of failing later while building nvtop.
  check_cxx_source_compiles("
    #include \"${PROJECT_SOURCE_DIR}/src/qmonitor/qmonitor.cpp\"
    int main() { return 0; }
  " QMonitor_API_USABLE)
  cmake_pop_check_state()
endif()

find_package_handle_standard_args(QMonitor REQUIRED_VARS
  QMonitor_INCLUDE_DIR QMonitor_PROTOCOL_INCLUDE_DIR QMonitor_LIBRARY
  Protobuf_FOUND Threads_FOUND QMonitor_API_USABLE)
if(QMonitor_FOUND AND NOT TARGET QMonitor::SDK)
  add_library(QMonitor::SDK UNKNOWN IMPORTED GLOBAL)
  set_target_properties(QMonitor::SDK PROPERTIES
    IMPORTED_LOCATION "${QMonitor_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${QMonitor_PROTOCOL_INCLUDE_DIR};${QMonitor_INCLUDE_DIR}"
    INTERFACE_LINK_LIBRARIES "protobuf::libprotobuf;Threads::Threads")
endif()
mark_as_advanced(QMonitor_INCLUDE_DIR QMonitor_PROTOCOL_INCLUDE_DIR QMonitor_LIBRARY QMonitor_API_USABLE)
unset(_QMonitor_roots)
