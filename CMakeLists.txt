cmake_minimum_required(VERSION 3.20)
project(PipeWireGenTL VERSION 0.1.0 LANGUAGES CXX)

include(GNUInstallDirs)
include(CTest)
find_package(PkgConfig REQUIRED)
pkg_check_modules(PipeWireAO REQUIRED IMPORTED_TARGET libpipewire-ao-0.3)

set(GENTL_PRODUCER_CORE_SOURCE_DIR "" CACHE PATH "Local GenTLProducerCore checkout")
if(GENTL_PRODUCER_CORE_SOURCE_DIR)
  function(add_gentl_core)
    set(BUILD_TESTING OFF)
    add_subdirectory("${GENTL_PRODUCER_CORE_SOURCE_DIR}" gentl-core EXCLUDE_FROM_ALL)
    get_directory_property(core_version DIRECTORY "${GENTL_PRODUCER_CORE_SOURCE_DIR}"
                           DEFINITION GenTLProducerCore_VERSION)
    if(core_version VERSION_LESS 0.2.8)
      message(FATAL_ERROR "GenTLProducerCore 0.2.8 or newer is required")
    endif()
  endfunction()
  add_gentl_core()
else()
  find_package(GenTLProducerCore 0.2.8 CONFIG REQUIRED)
endif()

foreach(module IN ITEMS tl interface device stream remote)
  set(xml "${CMAKE_CURRENT_SOURCE_DIR}/assets/xml/${module}.xml")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${xml}")
  file(READ "${xml}" XML_${module})
endforeach()
configure_file(src/xml.hpp.in generated/xml.hpp @ONLY)

add_library(pipewire-gentl SHARED src/backend.cpp src/capture.cpp)
target_include_directories(pipewire-gentl PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(pipewire-gentl PRIVATE GenTLProducerCore::copy_runtime PkgConfig::PipeWireAO)
target_compile_options(pipewire-gentl PRIVATE -Wall -Wextra -Wconversion -Wshadow)
set_target_properties(pipewire-gentl PROPERTIES
  OUTPUT_NAME PipeWireGenTL PREFIX "" SUFFIX ".cti"
  CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)
install(TARGETS pipewire-gentl LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}/gentl")

if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
