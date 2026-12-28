/*
 * common.h - Urados build shim for the vendored hostap control-interface
 * client (src/common/wpa_ctrl.c).
 *
 * This file is Urados-authored (Apache-2.0), NOT part of upstream hostap.
 * Upstream wpa_ctrl.c includes "common.h" for the os_* portability API
 * (declared in src/utils/os.h upstream). The Unix-socket build used by
 * Urados needs nothing else from that header: the UDP transport, which
 * is the only part that references wpa_printf()/MSG_* logging, is not
 * compiled in (see CONFIG_CTRL_IFACE_UNIX in network/Makefile). This
 * shim therefore just re-exports os.h.
 */
#ifndef URADOS_HOSTAP_COMMON_H
#define URADOS_HOSTAP_COMMON_H

#include "os.h"

#endif /* URADOS_HOSTAP_COMMON_H */
