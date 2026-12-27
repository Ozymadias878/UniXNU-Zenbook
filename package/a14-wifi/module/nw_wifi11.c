/* SPDX-License-Identifier: GPL-2.0 */
/* Starts cfg80211, mac80211 and ath11k on XNU and answers the board's questions about the link. The WCN6855 counterpart of
 * Ath12kWifi's nw_wifi.c (WCN7850), against the same interface (nw_abi.h). */
#include "lx11.h"
#include "lx_plat.h"
#include <net/mac80211.h>
#include "core.h"
#include "debug.h"
#include "nw_mhi.h"
#include "nw_qrtr.h"
#include "nw_mainline.h"
#include "nw_wifi.h"
#include "nw_board.h"
#include "nw_events.h"
#include "nw_control_endpoint.h"
#include "pci.h"
#include "hif.h"
#include "pcic.h"
#include <linux/firmware.h>
#include "wmi.h"
#include <linux/mhi.h>

int lx_init_cfg80211_init(void);
int lx_init_ieee80211_init(void);
void lx_exit_cfg80211_exit(void);
void lx_exit_ieee80211_exit(void);
int lx_init_ath11k_pci_init(void);
void lx_exit_ath11k_pci_exit(void);
int mhi_init_hook(void);
void nw_ath11k_sta_statistics(struct ieee80211_hw *hw, struct ieee80211_sta *sta, struct station_info *info);
bool nw_ath11k_resetting(struct ieee80211_hw *hw);
extern const struct bus_type mhi_bus_type;
extern unsigned int ath11k_debug_mask;

struct nw_wifi_stats nw_wifi_stats;
static struct ieee80211_hw *g_hw;
static bool cfg_started, mac_started, pci_started, mhi_started, qrtr_started;
void nw_wifi_hw_ready(struct ieee80211_hw *hw) { g_hw = hw; }

static bool has_text(const char *s, const char *w)
{
	for (; *s; s++) {
		const char *a = s, *b = w;

		while (*a && *b && *a == *b) { a++; b++; }
		if (!*b)
			return true;
	}
	return false;
}

/* The first time the chip reports that it crashed, its boot registers say where. */
static void log_tap(int level, const char *line)
{
	static bool done;
	const volatile u8 *m;
	u32 bhi;

	(void)level;
	if (done || !has_text(line, "MHI_CB_EE_RDDM") || !nw_board || !nw_board->bar)
		return;
	done = true;
	m = nw_board->bar;
	bhi = readl(m + 0x28);
	if (bhi >= nw_board->bar_len)
		bhi = 0x100;
	lx_log(3, "rddm: mhistatus %08x mhictrl %08x ee %08x bhi-status %08x err %08x dbg %08x %08x %08x",
	       readl(m + 0x48), readl(m + 0x38), readl(m + bhi + 0x28), readl(m + bhi + 0x2c),
	       readl(m + bhi + 0x30), readl(m + bhi + 0x34), readl(m + bhi + 0x38), readl(m + bhi + 0x3c));
}

/* ---- the start of the chip's firmware, with what the chip says about it ---- */
/* The board's way for this try: see A14Wifi.cpp. */
extern unsigned nw_wifi_try_flags;
void nw_wifi_memory_clean(void);
int mhi_init_mmio(struct mhi_controller *mhi_cntrl);
void lx_irq_raise_all(void);

void nw_mhi_pre_load(struct mhi_controller *c)
{
	lx_delay_ms(200);
	if (nw_wifi_try_flags & NW_TRY_CONTEXTS_FIRST)
		lx_log(6, "mhi: contexts programmed before the image: %d", mhi_init_mmio(c));
}

/* Before the chip is told to read an image, the image is written out of the processor's caches. */
void nw_mhi_write_reg(struct mhi_controller *c, void __iomem *addr, u32 val)
{
	if ((c->bhi && addr == c->bhi + 0x18) || (c->bhie && addr == c->bhie + 0x3c))
		nw_wifi_memory_clean();
	writel(val, addr);
}

static void boot_report(struct mhi_controller *c, unsigned ms)
{
	static u32 last[10];
	const volatile u8 *r = c->regs, *i = c->bhi, *e = c->bhie;
	u32 now[10] = { readl(r + 0x48), readl(r + 0x38), readl(i + 0x28), readl(i + 0x2c), readl(i + 0x30), readl(i + 0x34),
	                readl(i + 0x38), readl(i + 0x3c), e ? readl(e + 0x44) : 0, readl(r + 0x100) };

	if (ms && !memcmp(now, last, sizeof now))
		return;
	memcpy(last, now, sizeof now);
	lx_log(6, "boot +%u ms: mhistatus %08x mhictrl %08x ee %x bhi %08x err %08x dbg %08x %08x %08x image %08x", ms,
	       now[0], now[1], now[2], now[3], now[4], now[5], now[6], now[7], now[8]);
}

/* What Linux's debug registers and the memory say about a firmware that did not start. */
static void boot_failed(struct mhi_controller *c)
{
	struct ath11k_base *ab = dev_get_drvdata(c->cntrl_dev);
	const struct image_info *image = c->fbc_image;
	const struct firmware *fw;
	const __le64 *vec;     /* pairs of an address and a size */
	size_t at = 0;

	lx_log(6, "boot: q6 cookie %08x warm entry %08x reset cause %08x", ath11k_pcic_read32(ab, 0x01f80500),
	       ath11k_pcic_read32(ab, 0x01f80504), ath11k_pcic_read32(ab, 0x01f8060c));
	if (!image || request_firmware(&fw, c->fw_image, c->cntrl_dev))
		return;
	vec = (const __le64 *)image->bhi_vec;
	for (int i = 0; i < image->entries - 1 && at < fw->size; i++) {
		size_t n = min_t(size_t, fw->size - at, image->mhi_buf[i].len);

		lx_log(6, "boot: part %d at %llx size %llx: %s", i, le64_to_cpu(vec[2 * i]),
		       le64_to_cpu(vec[2 * i + 1]), memcmp(image->mhi_buf[i].buf, fw->data + at, n) ? "DIFFERS" : "intact");
		at += n;
	}
	release_firmware(fw);
}

/* mhi_sync_power_up with a shorter limit: a chip that starts does it within a second. It is left alone meanwhile, as Linux does: its
 * registers are read only after three seconds, and the interrupt handlers run without an interrupt once a second in case one is lost. */
int nw_mhi_start(struct mhi_controller *c)
{
	const u64 from = lx_now_ms();
	int ret = mhi_async_power_up(c);

	while (!ret && c->ee != MHI_EE_AMSS && lx_now_ms() - from < 8000) {
		wait_event_timeout(c->state_event, c->ee == MHI_EE_AMSS, 1000);
		if (lx_now_ms() - from >= 3000)
			boot_report(c, (unsigned)(lx_now_ms() - from));
		lx_irq_raise_all();
	}
	if (ret || c->ee == MHI_EE_AMSS)
		return ret;
	boot_failed(c);
	mhi_power_down(c, false);
	return -ETIMEDOUT;
}

/* The radio's address when its firmware has none: the board's file wlan_mac.bin ("address=" and twelve hex digits). */
static int hexval(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

void nw_board_mac(u8 *a)
{
	static u8 made[6];
	static bool have;
	const u8 *d;
	size_t n;

	if (!have && lx_plat->fw_get && !lx_plat->fw_get("wlan_mac.bin", &d, &n)) {
		size_t from = 0, k = 0;
		u8 m[6] = {};

		for (size_t i = 0; i < n; i++)
			if (d[i] == '=')
				from = i + 1;
		for (size_t i = from; i < n && k < 12; i++) {
			int v = hexval((char)d[i]);

			if (v < 0)
				break;
			m[k / 2] = (u8)(m[k / 2] << 4 | v);
			k++;
		}
		if (k == 12 && is_valid_ether_addr(m)) {
			memcpy(made, m, 6);
			have = true;
		}
	}
	if (!have) {
		for (int i = 0; i < 6; i++)
			made[i] = (u8)(lx_random_u32() ^ lx_now_ms() >> (i * 3));
		made[0] = (made[0] & 0xfe) | 0x02;
		have = true;
	}
	memcpy(a, made, 6);
}

void nw_wifi_irq_mode(int delivered) { lx_irq_polling(!delivered); }
void nw_wifi_poll(void) { nw_mainline_poll(); nw_wifi_control_poll(); }
void nw_wifi_irq_pending(uint32_t vectors)
{
	if (!nw_board)
		return;
	while (vectors) {
		unsigned bit = __builtin_ctz(vectors);

		vectors &= vectors - 1;
		lx_irq_raise(nw_board->irq_base + bit);
	}
}

unsigned nw_wifi_wait_ms(unsigned maximum)
{
	unsigned bounded;

	if (g_hw && nw_ath11k_resetting(g_hw))
		return min(maximum, 10u);
	if (nw_mainline_pending() || nw_wifi_control_pending())
		return 0;
	bounded = nw_mainline_next_wait_ms(maximum);
	return bounded ? lx_next_wait_ms(bounded) : 0;
}

void nw_wifi_set_platform(const struct lx_platform *p) { lx_plat = p; }

static u8 phy_mode(const struct rate_info *r, u32 mhz)
{
	if (r->flags & RATE_INFO_FLAGS_HE_MCS)
		return NW_PHY_11AX;
	if (r->flags & RATE_INFO_FLAGS_VHT_MCS)
		return NW_PHY_11AC;
	if (r->flags & RATE_INFO_FLAGS_MCS)
		return NW_PHY_11N;
	if (r->legacy)
		return mhz >= 4900 ? NW_PHY_11A : r->legacy <= 110 ? NW_PHY_11B : NW_PHY_11G;
	return NW_PHY_NONE;
}

static u8 bandwidth(u8 bw)
{
	switch (bw) {
	case RATE_INFO_BW_20: return NW_BW_20;
	case RATE_INFO_BW_40: return NW_BW_40;
	case RATE_INFO_BW_80: return NW_BW_80;
	case RATE_INFO_BW_160: return NW_BW_160;
	default: return NW_BW_UNKNOWN;
	}
}

void nw_wifi_link_state(char *text, int size)
{
	struct nw_wifi_status state, updated;
	struct station_info *info;
	struct ieee80211_sta *sta;
	const struct rate_info *r;
	u32 rate;

	text[0] = 0;
	nw_wifi_status_get(&state);
	if (!g_hw || state.state != NW_STA_UP)
		return;
	sta = ieee80211_find_sta_by_ifaddr(g_hw, state.bssid, NULL);
	info = sta ? kzalloc(sizeof(*info), GFP_KERNEL) : NULL;
	if (!info)
		return;
	nw_ath11k_sta_statistics(g_hw, sta, info);
	r = &info->txrate;
	rate = cfg80211_calculate_bitrate(&info->txrate);
	nw_mainline_link_info_update(state.bssid, rate, phy_mode(r, state.freq_mhz), r->mcs,
				     !r->nss && (r->flags & RATE_INFO_FLAGS_MCS) ? r->mcs / 8 + 1 : r->nss, bandwidth(r->bw));
	if ((info->filled & BIT_ULL(NL80211_STA_INFO_SIGNAL)) && info->signal < 0)
		nw_mainline_signal_update(state.bssid, info->signal);
	nw_wifi_status_get(&updated);
	snprintf(text, size, "freq %u rssi %d tx %u.%u Mbps flags %x mcs %u nss %u bw-code %u", state.freq_mhz, updated.signal_dbm,
		 rate / 10, rate % 10, r->flags, r->mcs, r->nss, r->bw);
	kfree(info);
}

/* Counts only: how data frames ended (the chip's release reasons, 0 is "the access point confirmed it"), and what arrived for all or for us. */
struct nw_a14_traffic nw_a14_traffic;

void nw_wifi_tx_reasons(char *text, int size)
{
	const struct nw_a14_traffic *t = &nw_a14_traffic;
	const struct ath11k *ar = g_hw ? g_hw->priv : NULL;
	unsigned decrypt = 0, reorder = 0;

	if (size <= 0)
		return;
	text[0] = 0;
	if (!ar)
		return;
	for (int i = 0; i < ARRAY_SIZE(ar->ab->soc_stats.rxdma_error); i++)
		decrypt += ar->ab->soc_stats.rxdma_error[i];
	for (int i = 0; i < ARRAY_SIZE(ar->ab->soc_stats.reo_error); i++)
		reorder += ar->ab->soc_stats.reo_error[i];
	snprintf(text, size, "confirmed %u, others %u %u %u %u %u %u %u; rx for all %u, for us %u, chip errors %u, order errors %u", t->tx[0], t->tx[1],
		 t->tx[2], t->tx[3], t->tx[4], t->tx[5], t->tx[6], t->tx[7], t->rx[0], t->rx[1], decrypt, reorder);
}

/* What the regulatory rules leave of each band, and what the last scans heard there; without network names. */
static spinlock_t g_diag_lock;
static bool g_diag_ready;
static char g_diag[256], g_country[3] = "XX";
static void diag_refresh(void)
{
	const struct ieee80211_regdomain *rd;
	struct ath11k *ar = g_hw ? g_hw->priv : NULL;
	unsigned open[NUM_NL80211_BANDS] = {}, listen[NUM_NL80211_BANDS] = {}, heard[2] = {};
	char cc[3] = "XX", text[256];

	if (!ar)
		return;
	rd = rcu_dereference_rtnl(g_hw->wiphy->regd);
	if (rd && rd->alpha2[0] >= 'A' && rd->alpha2[0] <= 'Z' && rd->alpha2[1] >= 'A' && rd->alpha2[1] <= 'Z') {
		cc[0] = rd->alpha2[0];
		cc[1] = rd->alpha2[1];
	}
	for (int b = 0; b < NUM_NL80211_BANDS; b++) {
		const struct ieee80211_supported_band *band = g_hw->wiphy->bands[b];

		for (int i = 0; band && i < band->n_channels; i++) {
			if (band->channels[i].flags & IEEE80211_CHAN_DISABLED)
				continue;
			open[b]++;
			listen[b] += !!(band->channels[i].flags & IEEE80211_CHAN_NO_IR);
		}
	}
	for (int i = 0, n = nw_wifi_bss_count(); i < n; i++) {
		struct nw_bss_info bss;

		if (!nw_wifi_bss_get(i, &bss))
			heard[bss.freq_mhz >= 4900]++;
	}
	snprintf(text, sizeof text, "country %s board-id %x chip %x channels 2g %u(%u) 5g %u(%u) 6g %u(%u) heard 2g %u 5g/6g %u", cc,
		 ar->ab->qmi.target.board_id, ar->ab->qmi.target.chip_id, open[NL80211_BAND_2GHZ], listen[NL80211_BAND_2GHZ],
		 open[NL80211_BAND_5GHZ], listen[NL80211_BAND_5GHZ], open[NL80211_BAND_6GHZ], listen[NL80211_BAND_6GHZ], heard[0], heard[1]);
	lx_shared_spin_lock(&g_diag_lock);
	memcpy(g_diag, text, sizeof text);
	memcpy(g_country, cc, sizeof cc);
	lx_shared_spin_unlock(&g_diag_lock);
}

size_t nw_wifi_diag_summary(char *text, size_t size)
{
	if (!text || !size)
		return 0;
	text[0] = 0;
	if (!g_diag_ready)
		return 0;
	lx_shared_spin_lock(&g_diag_lock);
	snprintf(text, size, "%s", g_diag);
	lx_shared_spin_unlock(&g_diag_lock);
	return strlen(text);
}

void nw_wifi_country_get(char cc[3])
{
	memcpy(cc, "XX", 3);
	if (!g_diag_ready)
		return;
	lx_shared_spin_lock(&g_diag_lock);
	memcpy(cc, g_country, 3);
	lx_shared_spin_unlock(&g_diag_lock);
}

int nw_wifi_start(const struct lx_platform *p, const struct nw_board *b)
{
	int r;

	lx_plat = p;
	nw_board = b;
	/* boot, QMI and PCI steps while the radio is new to this board; data and frames are never logged */
	ath11k_debug_mask = b->diagnostics ? ATH11K_DBG_BOOT | ATH11K_DBG_QMI | ATH11K_DBG_PCI | ATH11K_DBG_REG : 0;
	if (!g_diag_ready) {
		spin_lock_init(&g_diag_lock);
		g_diag_ready = true;
	}
	nw_wifi_buffer_pool_configure(12 * 1024 * 1024);
	lx_root_init();
	lx_log_tap = log_tap;
	nw_qrtr_init();
	r = nw_mainline_init();
	if (!r)
		r = lx_init_cfg80211_init();
	if (!r) {
		cfg_started = true;
		r = lx_init_ieee80211_init();
	}
	if (!r) {
		mac_started = true;
		r = mhi_init_hook();
	}
	if (!r) {
		mhi_started = true;
		r = nw_qrtr_mhi_register();
	}
	if (!r) {
		qrtr_started = true;
		nw_wifi_stats.stage = 1;
		r = lx_init_ath11k_pci_init();
	}
	if (r) {
		nw_wifi_stats.last_err = r;
		nw_wifi_stop();
		lx_log(3, "wifi: driver start failed: %d", r);
		return r;
	}
	pci_started = true;
	nw_wifi_stats.stage = 2;
	return 0;
}

int nw_wifi_step(void)
{
	static unsigned last_frames;
	static u64 next, reset_until;
	unsigned frames;
	bool moved;

	nw_wifi_control_poll();
	lx_pump();
	/* While crashed firmware starts again, requests wait: a radio switched on now would fail and stay off. */
	if (g_hw && nw_ath11k_resetting(g_hw)) {
		if (!reset_until)
			reset_until = lx_now_ms() + 20000;
		if (lx_now_ms() < reset_until)
			return lx_next_wait_ms(10) == 0;
	} else {
		reset_until = 0;
	}
	nw_mainline_run();
	if (g_hw && lx_now_ms() >= next) {
		char link[128];

		next = lx_now_ms() + 3000;
		nw_wifi_link_state(link, sizeof link);
		diag_refresh();
	}
	frames = nw_wifi_stats.frames;
	moved = frames != last_frames;
	last_frames = frames;
	return moved || nw_mainline_pending() || nw_wifi_control_pending() || lx_next_wait_ms(1000) == 0;
}

/* The radio is off while the laptop sleeps (sheng_wifi_sleep_radio), so its own suspend state is not used. */
int nw_wifi_m3_request(int enter) { (void)enter; return -EOPNOTSUPP; }
int nw_wifi_m3_state(void) { return NW_M3_AWAKE; }

void nw_wifi_stop(void)
{
	nw_mainline_shutdown();
	nw_wifi_control_shutdown();
	if (pci_started)
		lx_exit_ath11k_pci_exit();
	if (qrtr_started)
		nw_qrtr_mhi_unregister();
	if (mhi_started)
		bus_unregister(&mhi_bus_type);
	if (mac_started)
		lx_exit_ieee80211_exit();
	if (cfg_started)
		lx_exit_cfg80211_exit();
	pci_started = qrtr_started = mhi_started = mac_started = cfg_started = false;
	g_hw = NULL;
	nw_wifi_buffer_pool_configure(0);
}
