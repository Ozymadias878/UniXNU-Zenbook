/* SPDX-License-Identifier: GPL-2.0 */
/* ath11k's message functions, printing through the module's log (Ath12kWifi's nw_debug.c does the same for ath12k). */
#include "lx11.h"
#include "lx_plat.h"
#include "core.h"
#include "debug.h"

static void emit(int level, const char *fmt, va_list ap)
{
	char line[300];
	size_t n;

	vsnprintf(line, sizeof line, fmt, ap);
	n = strlen(line);
	if (n && line[n - 1] == '\n')
		line[n - 1] = 0;
	lx_plat->log(level, line);
	if (lx_log_tap)
		lx_log_tap(level, line);
}

#define EMIT(level) do { va_list ap; va_start(ap, fmt); emit(level, fmt, ap); va_end(ap); } while (0)
void ath11k_info(struct ath11k_base *ab, const char *fmt, ...) { (void)ab; EMIT(6); }
void ath11k_err(struct ath11k_base *ab, const char *fmt, ...) { (void)ab; EMIT(3); }
void ath11k_warn(struct ath11k_base *ab, const char *fmt, ...) { (void)ab; EMIT(4); }
void __ath11k_dbg(struct ath11k_base *ab, enum ath11k_debug_mask mask, const char *fmt, ...)
{
	(void)ab;
	if (ath11k_debug_mask & mask)
		EMIT(7);
}

void ath11k_dbg_dump(struct ath11k_base *ab, enum ath11k_debug_mask mask, const char *msg,
		     const char *prefix, const void *buf, size_t len)
{
	(void)ab; (void)mask; (void)msg; (void)prefix; (void)buf; (void)len;	/* never print frames */
}
