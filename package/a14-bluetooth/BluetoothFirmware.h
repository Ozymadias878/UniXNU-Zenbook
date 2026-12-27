/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef A14_BLUETOOTH_FIRMWARE_H
#define A14_BLUETOOTH_FIRMWARE_H
#include <stddef.h>
#include <stdint.h>
/* tools/make-account-addon.py puts the files there. */
#define A14_BT_FIRMWARE_ROOT "/private/var/ngpu/firmware/qca"
#ifdef __cplusplus
extern "C" {
#endif
/* "qca/<file>", as Linux's btqca.c asks for it. 0 or an errno: EAGAIN before the files are there. The caller frees data with IOFreeData. */
int a14_bt_firmware_read(const char *name, uint8_t **data, size_t *size);
#ifdef __cplusplus
}
#endif
#endif
