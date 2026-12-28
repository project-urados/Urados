/*
 * includes.h - Urados build shim for the vendored hostap control-interface
 * client (src/common/wpa_ctrl.c).
 *
 * This file is Urados-authored (Apache-2.0), NOT part of upstream hostap.
 * Upstream wpa_ctrl.c starts with #include "includes.h", which in a full
 * hostap build pulls in the project's portability layer. Urados builds
 * only the Unix-socket control client on Linux/glibc, so this shim
 * provides exactly the system headers that code needs. The vendored
 * wpa_ctrl.c itself is kept byte-for-byte identical to upstream
 * (BSD-3-Clause, see network/third_party/BSD-3-Clause.txt) so it can be
 * re-synced from upstream without merge conflicts.
 */
#ifndef URADOS_HOSTAP_INCLUDES_H
#define URADOS_HOSTAP_INCLUDES_H

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "os.h"

#endif /* URADOS_HOSTAP_INCLUDES_H */
