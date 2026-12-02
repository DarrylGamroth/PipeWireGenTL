option(PIPEWIRE_GENTL_INTEGRATION_TESTS "Test with Iris and a private PipeWireAO core" OFF)
set(GENAPI_SCHEMA "" CACHE FILEPATH "GenApi 1.1 schema for XML validation")

option(PIPEWIRE_GENTL_FETCH_GENAPI_SCHEMA "Download the EMVA GenApi 1.1 schema for XML tests" OFF)
if(PIPEWIRE_GENTL_FETCH_GENAPI_SCHEMA AND NOT GENAPI_SCHEMA)
  include("${PROJECT_SOURCE_DIR}/cmake/GenApiSchema.cmake")
  fetch_genapi_schema(GENAPI_SCHEMA)
endif()

if(GENAPI_SCHEMA)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  file(GLOB xml_files "${PROJECT_SOURCE_DIR}/assets/xml/*.xml")
  add_test(NAME pipewire-gentl-xml COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/validate_xml.py" "${GENAPI_SCHEMA}" ${xml_files})
endif()

if(PIPEWIRE_GENTL_INTEGRATION_TESTS)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  pkg_get_variable(default_module_dir libpipewire-ao-0.3 moduledir)
  pkg_get_variable(default_spa_dir libspa-ao-0.2 plugindir)
  set(PIPEWIREAO_MODULE_DIR "${default_module_dir}" CACHE PATH "PipeWireAO daemon modules")
  set(PIPEWIREAO_SPA_PLUGIN_DIR "${default_spa_dir}" CACHE PATH "PipeWireAO SPA plugins")
  set(PIPEWIREAO_CONFIG_DIR "${PipeWireAO_PREFIX}/share/pipewire-ao" CACHE PATH "PipeWireAO client configuration")
  find_program(PIPEWIREAO_DAEMON pipewire-ao HINTS "${PipeWireAO_PREFIX}/bin" REQUIRED)
  find_path(IRIS_INCLUDE_DIR iris.h REQUIRED)
  find_library(IRIS_LIBRARY iris REQUIRED)

  add_executable(pipewire-gentl-integration integration.cpp)
  target_include_directories(pipewire-gentl-integration PRIVATE "${IRIS_INCLUDE_DIR}")
  target_link_libraries(pipewire-gentl-integration PRIVATE "${IRIS_LIBRARY}" PkgConfig::PipeWireAO)
  target_compile_features(pipewire-gentl-integration PRIVATE cxx_std_20)
  target_compile_options(pipewire-gentl-integration PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME pipewire-gentl-iris COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/private_core.py"
    "${PIPEWIREAO_DAEMON}" "${PIPEWIREAO_CONFIG_DIR}"
    "${PIPEWIREAO_MODULE_DIR}" "${PIPEWIREAO_SPA_PLUGIN_DIR}"
    "$<TARGET_FILE:pipewire-gentl-integration>" "$<TARGET_FILE:pipewire-gentl>")
  set_tests_properties(pipewire-gentl-iris PROPERTIES TIMEOUT 25)
endif()
