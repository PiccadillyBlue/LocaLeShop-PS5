/* Static libsmb2 config.h for PS5 (ps5-payload-dev/sdk FreeBSD POSIX) & Linux host tests */
#ifndef LIBSMB2_LOCAL_CONFIG_H
#define LIBSMB2_LOCAL_CONFIG_H

#define HAVE_DEV_URANDOM 1
#define HAVE_ARPA_INET_H 1
#define HAVE_ERRNO_H 1
#define HAVE_FCNTL_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_LINGER 1
#define HAVE_NETDB_H 1
#define HAVE_NETINET_IN_H 1
#define HAVE_NETINET_TCP_H 1
#define HAVE_POLL_H 1
#define HAVE_SOCKADDR_STORAGE 1
#define HAVE_STDINT_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRINGS_H 1
#define HAVE_STRING_H 1
#define HAVE_STRUCT_ADDRINFO 1
#define HAVE_STRUCT_IOVEC 1
#define HAVE_SYS_ERRNO_H 1
#define HAVE_SYS_FCNTL_H 1
#define HAVE_SYS_IOCTL_H 1
#define HAVE_SYS_POLL_H 1
#define HAVE_SYS_SOCKET_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TIME_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_SYS_UIO_H 1
#define HAVE_SYS_UNISTD_H 1
#define HAVE_TIME_H 1
#define HAVE_UNISTD_H 1
#define STDC_HEADERS 1

#if defined(__FreeBSD__) || defined(__PROSPERO__)
#define HAVE_SOCKADDR_LEN 1
#endif

#ifndef _U_
#define _U_ __attribute__((unused))
#endif

#define PACKAGE "libsmb2"
#define PACKAGE_NAME "libsmb2"
#define PACKAGE_VERSION "6.2.0"
#define VERSION "6.2.0"

#endif /* LIBSMB2_LOCAL_CONFIG_H */
