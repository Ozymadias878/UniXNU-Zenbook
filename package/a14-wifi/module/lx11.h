/* What Linux's ath11k uses beyond the shims Ath12kWifi has for ath12k. This board has no DMI table, no device tree nodes for the
 * radio and no system sleep, so those answers are "none". */
#ifndef LX11_H
#define LX11_H
#include "lx_pci.h"
struct ath11k_base; struct ath11k; struct ath11k_vif; struct ath11k_sta;
typedef unsigned long kernel_ulong_t;
#define swab32(x) __builtin_bswap32(x)
#define prefetch(p) __builtin_prefetch(p)
static inline void memset32(u32 *p, u32 v, size_t n) { while (n--) *p++ = v; }

/* The DMA window is shared memory in one coherency domain with the radio: both kinds of allocation are the same. */
#define dma_alloc_noncoherent(d, n, h, dir, f) lx_dma_alloc(d, n, h)
#define dma_free_noncoherent(d, n, p, h, dir) lx_dma_free(d, n, p, h)

enum { DMI_NONE, DMI_BOARD_VENDOR, DMI_PRODUCT_NAME };
struct dmi_strmatch { int slot; const char *substr; };
struct dmi_system_id { struct dmi_strmatch matches[4]; void *driver_data; };
#define DMI_MATCH(s, t) { s, t }
#define dmi_first_match(table) ((void)(table), (const struct dmi_system_id *)0)
#define PM_HIBERNATION_PREPARE 1
#define PM_SUSPEND_PREPARE 3
#define unregister_pm_notifier(n) 0
#define of_machine_is_compatible(c) 0
#define of_property_present(np, n) 0
#define of_find_node_by_type(np, t) ((struct device_node *)0)
#define of_reserved_mem_region_to_resource(np, i, r) (-ENOENT)
#define resource_size(r) ((r)->end - (r)->start + 1)
#define devm_ioremap(d, a, n) ((void *)0)
/* What this try of the chip's start does differently (A14Wifi.cpp). */
#define NW_TRY_CONTEXTS_FIRST 1u
struct ath11k_base;
void nw_ath11k_crashed(struct ath11k_base *ab);
struct mhi_controller;
int nw_mhi_start(struct mhi_controller *c);
void nw_mhi_write_reg(struct mhi_controller *c, void __iomem *addr, u32 val);
/* The board's address for this radio (nw_wifi11.c). */
void nw_board_mac(u8 *a);
struct nw_a14_traffic { u32 tx[8], rx[2]; };
extern struct nw_a14_traffic nw_a14_traffic;
#define device_get_mac_address(d, a) ((void)(d), (void)(a), -ENOENT)
#endif
