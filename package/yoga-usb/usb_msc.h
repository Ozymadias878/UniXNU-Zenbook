/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdint.h>
#include "xhci.h"

#ifdef __cplusplus
extern "C" {
#endif

#define YOGA_USB_SECTOR_BYTES 512u
#define YOGA_USB_READ_BYTES   65536u

struct yoga_usb_msc {
    struct xhci controller;
    struct xhci_device device;
    uint32_t in_endpoint, out_endpoint, tag, sectors, step;
    uint32_t burst[2];
    uint32_t sync_unsupported, sync_sense;
    uint64_t read_commands, read_payload, read_status;
    uint8_t *command, *status, *scratch, *buffer;
    /* What a restart needs, how long to wait before one, and what happened. */
    uintptr_t mmio;
    uint8_t *dma;
    uint64_t dma_bus, dma_size;
    uint32_t timeout_us, restarts, restart_failures, longest_us;
    int lost;           /* the last restart failed */
    /* `buffer`, when it is not in the arena: ordinary cached memory, which the processor copies many times faster than the arena's.
     * `cache` writes back and drops what the caches hold of it, before and after the controller uses it. */
    uint64_t data_bus;
    void (*cache)(const uint8_t *data, uint32_t bytes);
    void (*restarting)(void);   /* called before each restart, or null */
};

int yoga_usb_msc_start(struct yoga_usb_msc *msc, uintptr_t mmio, uint8_t *dma,
                       uint64_t dma_bus, uint64_t dma_size);
/* Moves `buffer` to YOGA_USB_READ_BYTES of cached, contiguous and equally aligned memory, or without `data` back into the arena. */
int yoga_usb_msc_use(struct yoga_usb_msc *msc, uint8_t *data, uint64_t bus, void (*cache)(const uint8_t *data, uint32_t bytes));
int yoga_usb_msc_read(struct yoga_usb_msc *msc, uint32_t lba, uint32_t sectors);
int yoga_usb_msc_write(struct yoga_usb_msc *msc, uint32_t lba, uint32_t sectors);
int yoga_usb_msc_sync(struct yoga_usb_msc *msc);
/* Reset the controller and enumerate the drive again. `buffer` keeps its bytes.
 * Reads and writes do this themselves. The panic log calls it after it takes the
 * transport from a CPU that is stopped. */
int yoga_usb_msc_restart(struct yoga_usb_msc *msc);

#ifdef __cplusplus
}
#endif
