prefix=${pcfiledir}/@RKMEDIA_PC_TO_PREFIX@
exec_prefix=${prefix}/@CMAKE_INSTALL_BINDIR@
libdir=${prefix}/@CMAKE_INSTALL_LIBDIR@
includedir=${prefix}/@CMAKE_INSTALL_INCLUDEDIR@

Name: libeasymedia
Description: Easy Media interface library
Version: @LIBRARY_VERSION@
Libs: -L${libdir} @RKMEDIA_PC_EASYMEDIA_LIBS@
Libs.private:
Cflags: -I${includedir} -I${includedir}/easymedia@RKMEDIA_PC_DEFINITIONS@
