/* config.h.  Generated from config.h.in by configure.  */
/* config.h.in.  Generated from configure.ac by autoheader.  */

/* Define to 1 to enable debugging messages */
/* #undef BINDFS_DEBUG */

/* FUSE API VERSION = 3.4 */
#define FUSE_USE_VERSION 34

/* Define to 1 if you have the <dlfcn.h> header file. */
#define HAVE_DLFCN_H 1

/* Have FUSE >= 2.9.0 */
/* #undef HAVE_FUSE_29 */

/* Have FUSE >= 3.0 */
#define HAVE_FUSE_3 1

/* Define to 1 if fuse_conn_info has want_ext */
#define HAVE_FUSE_CONN_WANT_EXT 1

/* Have FUSE >= 1.0.0 */
/* #undef HAVE_FUSE_T */

/* Define to 1 if you have the 'getxattr' function. */
#define HAVE_GETXATTR 1

/* Define to 1 if you have the <inttypes.h> header file. */
#define HAVE_INTTYPES_H 1

/* Define to 1 if you have the 'lgetxattr' function. */
#define HAVE_LGETXATTR 1

/* Define to 1 if you have the 'listxattr' function. */
#define HAVE_LISTXATTR 1

/* Define to 1 if you have the 'llistxattr' function. */
#define HAVE_LLISTXATTR 1

/* Define to 1 if you have the 'lremovexattr' function. */
#define HAVE_LREMOVEXATTR 1

/* Define to 1 if you have the 'lsetxattr' function. */
#define HAVE_LSETXATTR 1

/* Define to 1 if you have the 'lutimes' function. */
#define HAVE_LUTIMES 1

/* Define to 1 if you have the 'removexattr' function. */
#define HAVE_REMOVEXATTR 1

/* Define to 1 if you have the 'setxattr' function. */
#define HAVE_SETXATTR 1

/* Define if struct stat has st_mtim.tv_nsec etc. */
#define HAVE_STAT_NANOSEC 1

/* Define to 1 if you have the <stdint.h> header file. */
#define HAVE_STDINT_H 1

/* Define to 1 if you have the <stdio.h> header file. */
#define HAVE_STDIO_H 1

/* Define to 1 if you have the <stdlib.h> header file. */
#define HAVE_STDLIB_H 1

/* Define to 1 if you have the <strings.h> header file. */
#define HAVE_STRINGS_H 1

/* Define to 1 if you have the <string.h> header file. */
#define HAVE_STRING_H 1

/* Define to 1 if 'want_ext' is a member of 'struct fuse_conn_info'. */
#define HAVE_STRUCT_FUSE_CONN_INFO_WANT_EXT 1

/* Define to 1 if you have the <sys/file.h> header file. */
#define HAVE_SYS_FILE_H 1

/* Define to 1 if you have the <sys/stat.h> header file. */
#define HAVE_SYS_STAT_H 1

/* Define to 1 if you have the <sys/types.h> header file. */
#define HAVE_SYS_TYPES_H 1

/* Define to 1 if you have the <unistd.h> header file. */
#define HAVE_UNISTD_H 1

/* Define to 1 if you have the 'utimensat' function. */
#define HAVE_UTIMENSAT 1

/* Define to the sub-directory where libtool stores uninstalled libraries. */
#define LT_OBJDIR ".libs/"

/* Name of package */
#define PACKAGE "bindfs"

/* Define to the address where bug reports for this package should be sent. */
#define PACKAGE_BUGREPORT "martin.partel@gmail.com"

/* Define to the full name of this package. */
#define PACKAGE_NAME "bindfs"

/* Define to the full name and version of this package. */
#define PACKAGE_STRING "bindfs 1.18.4"

/* Define to the one symbol short name of this package. */
#define PACKAGE_TARNAME "bindfs"

/* Define to the home page for this package. */
#define PACKAGE_URL ""

/* Define to the version of this package. */
#define PACKAGE_VERSION "1.18.4"

/* Define to 1 if all of the C89 standard headers exist (not just the ones
   required in a freestanding environment). This macro is provided for
   backward compatibility; new code need not use it. */
#define STDC_HEADERS 1

/* Version number of package */
#define VERSION "1.18.4"
