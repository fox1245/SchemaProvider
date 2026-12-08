find_path(NGHTTP2_INCLUDE_DIR NAMES nghttp2/nghttp2.h
  HINTS "${NGHTTP2_ROOT}" ENV NGHTTP2_ROOT
  PATH_SUFFIXES include)
find_library(NGHTTP2_LIBRARY NAMES nghttp2
  HINTS "${NGHTTP2_ROOT}" ENV NGHTTP2_ROOT
  PATH_SUFFIXES lib lib64)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(nghttp2
  REQUIRED_VARS NGHTTP2_LIBRARY NGHTTP2_INCLUDE_DIR)

if(nghttp2_FOUND AND NOT TARGET nghttp2::nghttp2)
  add_library(nghttp2::nghttp2 UNKNOWN IMPORTED)
  set_target_properties(nghttp2::nghttp2 PROPERTIES
    IMPORTED_LOCATION "${NGHTTP2_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${NGHTTP2_INCLUDE_DIR}")
endif()
mark_as_advanced(NGHTTP2_INCLUDE_DIR NGHTTP2_LIBRARY)
