# Run after a program is linked: cmake -DEXECUTABLE=<file> -DTARGET=<name> -DSOURCE_DIR=<tree> -P
# Writes <file>.performance-link.json, which binds the linked bytes to the revision they were
# built at. A program that was not relinked after the checkout moved keeps its old stamp, so a
# measurement can tell it from one built from the requested revision.
if(NOT EXISTS "${EXECUTABLE}")
  message(FATAL_ERROR "no program to stamp: ${EXECUTABLE}")
endif()
file(SHA256 "${EXECUTABLE}" _program_sha256)
execute_process(COMMAND git rev-parse HEAD
  WORKING_DIRECTORY "${SOURCE_DIR}"
  OUTPUT_VARIABLE _source_sha OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT _source_sha MATCHES "^[0-9a-f]+$")
  set(_source_sha "unknown")
endif()
file(WRITE "${EXECUTABLE}.performance-link.json"
  "{\n"
  "  \"schema\": \"luminumbra.performance_link.v1\",\n"
  "  \"target\": \"${TARGET}\",\n"
  "  \"sha256\": \"${_program_sha256}\",\n"
  "  \"source_sha\": \"${_source_sha}\"\n"
  "}\n")
