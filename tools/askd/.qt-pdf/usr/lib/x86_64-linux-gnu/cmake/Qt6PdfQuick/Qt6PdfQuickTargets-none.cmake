#----------------------------------------------------------------
# Generated CMake target import file for configuration "None".
#----------------------------------------------------------------

# Commands may need to know the format version.
set(CMAKE_IMPORT_FILE_VERSION 1)

# Import target "Qt6::PdfQuick" for configuration "None"
set_property(TARGET Qt6::PdfQuick APPEND PROPERTY IMPORTED_CONFIGURATIONS NONE)
set_target_properties(Qt6::PdfQuick PROPERTIES
  IMPORTED_LOCATION_NONE "${_IMPORT_PREFIX}/lib/x86_64-linux-gnu/libQt6PdfQuick.so.6.8.0"
  IMPORTED_SONAME_NONE "libQt6PdfQuick.so.6"
  )

list(APPEND _cmake_import_check_targets Qt6::PdfQuick )
list(APPEND _cmake_import_check_files_for_Qt6::PdfQuick "${_IMPORT_PREFIX}/lib/x86_64-linux-gnu/libQt6PdfQuick.so.6.8.0" )

# Commands beyond this point should not need to know the version.
set(CMAKE_IMPORT_FILE_VERSION)
