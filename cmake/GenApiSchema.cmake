# Use the standalone EMVA GenApi 1.1 schema for XML tests.
function(fetch_genapi_schema variable)
  if(${variable})
    return()
  endif()
  set(schema_dir "${CMAKE_BINARY_DIR}/_deps/genapi-schema-1.1")
  set(schema "${schema_dir}/GenApiSchema_Version_1_1.xsd")
  if(NOT EXISTS "${schema}")
    set(archive "${schema}.zip")
    file(MAKE_DIRECTORY "${schema_dir}")
    file(DOWNLOAD
      "https://www.emva.org/wp-content/uploads/GenApiSchema_Version_1_1.xsd_.zip"
      "${archive}" TLS_VERIFY ON TIMEOUT 60
      EXPECTED_HASH SHA256=6dc9e3dd8b235a89b34423db3cf2bc10fd4f1ffd600bd3eb453a20858ce9ea9b)
    file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${schema_dir}")
  endif()
  file(SHA256 "${schema}" schema_hash)
  if(NOT schema_hash STREQUAL "4e9ca2e419925cba39ee8e3d28f6ead693b5e0bbe75a9a171c9d41999be11ee2")
    message(FATAL_ERROR "Unexpected SHA-256 for the cached EMVA GenApi 1.1 schema")
  endif()
  set(${variable} "${schema}" PARENT_SCOPE)
endfunction()
