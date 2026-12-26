/* SPDX-License-Identifier: GPL-2.0 */
/* AirDrop's own radio link (AWDL) is written against ath12k, so this board has none: the station code calls these instead. */
#include "lx11.h"
#include "nw_p2p_awdl.h"
#include "nw_awdl_bridge.h"

void nw_awdl_bridge_init(void) {}
void nw_awdl_bridge_drain_scan_events(void) {}
void nw_awdl_bridge_preempt_roc(unsigned reason) { (void)reason; }
void nw_awdl_bridge_quiesce_p2p_device(unsigned reason) { (void)reason; }
void nw_awdl_bridge_step(void) {}
unsigned nw_awdl_bridge_next_wait_ms(unsigned maximum) { return maximum; }
int nw_awdl_bridge_pending(void) { return 0; }
void nw_awdl_bridge_shutdown(void) {}
void nw_awdl_bridge_radio_off(void) {}
