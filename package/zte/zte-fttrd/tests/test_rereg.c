/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host test: a slave whose upstream hardly gets through while another one is
 * in service. Runs zx201_olt.c and omci_olt.c against a small model of the
 * mini-OLT and two slaves, with its own clock. Also slaves that lose their
 * light or hang, after a start of the daemon (zx201_olt_hw_init) with either
 * receiver, with the static map and with the hardware DBA. And the register
 * set each board and mini-OLT gets:
 *   cc -std=gnu11 -Wall -Wextra -I../src test_rereg.c ../src/loid_auth.c ../src/zx201_dba.c
 */
#include <arpa/inet.h>
#include <assert.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int sim_ioctl(int fd, unsigned long cmd, ...);
static int sim_usleep(unsigned int us);
static int sim_clock(int id, struct timespec *ts);
static ssize_t sim_send(int fd, const void *buf, size_t n, int flags);
static ssize_t sim_recv(int fd, void *buf, size_t n, int flags);
static int sim_open(const char *path, int flags, ...);

#define ZX201_DBA_SAVE "test_rereg.dba-hw.orig"
#define ZX201_DBA_GUARD "test_rereg.dba-hw.arming"
#define open sim_open
#define ioctl sim_ioctl
#define usleep sim_usleep
#define clock_gettime sim_clock
#define send sim_send
#define recv sim_recv
#include "../src/zx201_olt.c"
#include "../src/omci_olt.c"

static struct slave {
	bool here;
	uint8_t st;		/* 3, 4, 5: O3, O4, O5 */
	uint8_t id;
	uint8_t sn[8];
	unsigned int bad;	/* registrations from now on that come out bad */
	bool quiet;		/* bad, but without BIP errors */
	bool noisy;		/* BIP errors, but every answer gets through */
	bool flood;		/* bad: an error in every burst, not every third */
	bool idle;		/* hardware DBA: only the one OMCC burst per map */
	bool cut;		/* its light does not arrive */
	bool gasp;		/* sends a dying gasp */
	bool hung;		/* sends bursts, but answers no OMCI */
	bool uncounted;		/* its bursts are not counted */
	uint32_t alm;		/* its alarm word while it is lit */
	uint16_t mute_me;	/* never answers requests for this ME */
	uint8_t sync;		/* MIB data sync it reports */
	uint8_t gem_res;	/* result of a Get on its GEM port */
	unsigned int resets;	/* MIB resets */
	unsigned int regs;
	int64_t said_us;	/* last PLOAMu */
	uint32_t det;		/* bursts counted since the last read */
} sl[2];

/* The board and its setting for the next hw_start() */
static uint32_t chip_id = 0x201d0000U;
static uint8_t native_auto, urx_profile;
/* Writes of the last hw_start(), and what it told every slave */
static struct { uint32_t reg, val; } wlog[8192];
static unsigned int wlog_n;
static uint8_t sent_t3[2], sent_flags;

static struct fttr_ctx ctx;
static int64_t now_us;
static uint32_t regs[0xc0000];
static uint32_t urx_tcont[0x1000];
/* Counter tables: 24 words per slave upstream, 2 downstream; clear on read */
static bool counters;
static unsigned int cnt_reads, cnt_stuck;
static uint32_t cnt_up[FTTR_MAX_ONUS * 24], cnt_down[FTTR_MAX_ONUS * 2];
static uint32_t frames_us, sop, bip, rnd, laser_restarts;
static struct zx201_omci_frame rxq[64];
static uint16_t fail_send_me;
static struct zx201_omci_frame failed_send;
static unsigned int rxn;
static struct { uint32_t hi, lo; } bwm_cap[FTTR_MAX_ONUS * 2 + 4];
static unsigned int bwm_cap_n;

static bool is_bad(const struct slave *s)
{
	return s->st == 5U && s->regs <= s->bad;
}

static int sim_clock(int id, struct timespec *ts)
{
	(void)id;
	ts->tv_sec = now_us / 1000000;
	ts->tv_nsec = now_us % 1000000 * 1000;
	return 0;
}

/* 125 us frames: one burst per slave in O5, a BIP error every third burst */
static int sim_usleep(unsigned int us)
{
	now_us += us;
	frames_us += us;
	for (; frames_us >= 125U; frames_us -= 125U) {
		regs[ZX201_REG_DTX_SUPERCNT]++;
		for (int i = 0; i < 2; i++) {
			if (sl[i].st != 5U || sl[i].cut)
				continue;
			if (sl[i].idle && ctx.dba_hw &&
			    regs[ZX201_REG_DTX_SUPERCNT] % FTTR_DBA_FRAMES_PER_MAP)
				continue;
			sop++;
			sl[i].det += !sl[i].uncounted;
			if (((is_bad(&sl[i]) && !sl[i].quiet) || sl[i].noisy) &&
			    (sl[i].flood || sop % 3U == 0U))
				bip++;
		}
	}
	return 0;
}

static void ploamd(void)
{
	const uint32_t d0 = regs[ZX201_REG_PLOAMD_DATA0], d1 = regs[ZX201_REG_PLOAMD_DATA1];
	const uint32_t d2 = regs[ZX201_REG_PLOAMD_DATA2];
	const uint8_t sn[8] = {
		(uint8_t)d0, (uint8_t)(d1 >> 24), (uint8_t)(d1 >> 16), (uint8_t)(d1 >> 8),
		(uint8_t)d1, (uint8_t)(d2 >> 24), (uint8_t)(d2 >> 16), (uint8_t)(d2 >> 8)
	};

	if (d0 >> 16 == 0xff01U)
		sent_flags = (uint8_t)(d2 >> 16);
	if (d0 >> 16 == 0xff14U) {
		sent_t3[0] = (uint8_t)(d0 >> 8);
		sent_t3[1] = (uint8_t)d0;
	}
	for (int i = 0; i < 2; i++) {
		struct slave *s = &sl[i];

		if ((d0 >> 16 & 0xffU) == 0x03U && s->st == 3U && !memcmp(sn, s->sn, 8)) {
			s->id = (uint8_t)(d0 >> 8);
			s->st = 4;
		} else if ((d0 >> 16 & 0xffU) == 0x05U && s->st > 3U && d0 >> 24 == s->id) {
			s->st = 3;
			s->said_us = now_us + 3000000;
		}
	}
}

/* A slave in O3 or O4 answers the next look at the PLOAMu FIFO */
static uint32_t ploamu(void)
{
	for (int i = 0; i < 2; i++) {
		struct slave *s = &sl[i];
		const uint8_t *n = s->sn;

		if (s->gasp && s->st == 5U && !(regs[ZX201_REG_URX_RXCFG] & 1U << 8)) {
			s->gasp = false;
			regs[ZX201_REG_UPPPFDT0] = (uint32_t)s->id << 24 | 0x030000U;
			regs[ZX201_REG_UPPPFDT3] = 0x4010U;
			return 1U;
		}
		if (s->cut)
			continue;
		if (!s->here || !ctx.laser_on || (s->st != 3U && s->st != 4U) ||
		    now_us < s->said_us + 100000)
			continue;
		s->said_us = now_us;
		regs[ZX201_REG_UPPPFDT0] = (s->st == 4U ? (uint32_t)s->id << 24 : 0xff000000U) |
					   0x010000U | (uint32_t)n[0] << 8 | n[1];
		regs[ZX201_REG_UPPPFDT1] = (uint32_t)n[2] << 24 | (uint32_t)n[3] << 16 |
					   (uint32_t)n[4] << 8 | n[5];
		regs[ZX201_REG_UPPPFDT2] = (uint32_t)n[6] << 24 | (uint32_t)n[7] << 16;
		regs[ZX201_REG_UPPPFDT3] = s->st == 4U ? 0x4110U : 0x4410U;
		regs[ZX201_REG_UPPPFDT4] = 0x377905c3U;
		if (s->st == 4U) {
			s->st = 5;
			s->regs++;
		}
		return 1U;
	}
	return 0U;
}

static int sim_open(const char *path, int flags, ...)
{
	(void)path;
	(void)flags;
	return 77;	/* only handed to sim_ioctl(); closing it fails */
}

/* URX tables: T-CONT entries as written, alarm words, burst counts */
static uint32_t urx_read(void)
{
	const uint32_t mem = regs[ZX201_REG_URX_IND_CMD] >> 20 & 0xffU;
	const uint32_t a = regs[ZX201_REG_URX_IND_CMD] & 0xfffffU;
	uint32_t v;

	if (mem == ZX201_URX_MEM_TCONT)
		return urx_tcont[a & 0xfffU];
	if (mem == ZX201_URX_MEM_ONU_ALARM) {
		for (int i = 0; i < 2; i++) {
			if (sl[i].st == 5U && a == sl[i].id)
				return sl[i].cut ? ZX201_URX_ALARM_LOSI | ZX201_URX_ALARM_LOFI :
				       sl[i].alm | ZX201_URX_ALARM_DOWI;
		}
		return ZX201_URX_ALARM_LOSI;
	}
	if (mem != ZX201_URX_MEM_ONU_INFO)
		return 0;
	for (int i = 0; i < 2; i++) {
		if (sl[i].st == 5U && a == sl[i].id * ZX201_URX_ONU_INFO_WORDS + ZX201_URX_INFO_BURST) {
			v = sl[i].det & 0xffffU;
			sl[i].det = 0;
			return v << 16;
		}
	}
	return 0;
}

static void count_read(uint32_t *word, uint32_t data0)
{
	assert((word >= cnt_up && word < &cnt_up[FTTR_MAX_ONUS * 24]) ||
	       (word >= cnt_down && word < &cnt_down[FTTR_MAX_ONUS * 2]));
	if (++cnt_reads == cnt_stuck)
		return;
	regs[data0] = *word;
	*word = 0;
}

static int sim_ioctl(int fd, unsigned long cmd, ...)
{
	struct zx201_kreq *r;
	uint32_t reg, val;
	va_list ap;

	(void)fd;
	va_start(ap, cmd);
	r = va_arg(ap, struct zx201_kreq *);
	va_end(ap);
	if (cmd != ZX201_IOC_READ && cmd != ZX201_IOC_WRITE)
		return 0;
	reg = ((uint32_t)r->address[0] << 24 | (uint32_t)r->address[1] << 16 |
	       (uint32_t)r->address[2] << 8 | r->address[3]) >> 7;
	assert(reg < sizeof(regs) / sizeof(regs[0]));
	if (cmd == ZX201_IOC_WRITE) {
		val = (uint32_t)r->data[0] << 24 | (uint32_t)r->data[1] << 16 |
		      (uint32_t)r->data[2] << 8 | r->data[3];
		if (wlog_n < sizeof(wlog) / sizeof(wlog[0])) {
			wlog[wlog_n].reg = reg;
			wlog[wlog_n++].val = val;
		}
		if (reg == ZX201_REG_PLOAMD_CTRL)
			ploamd();
		else if (reg == ZX201_REG_URX_GASP)
			regs[reg] &= ~val;
		else
			regs[reg] = val;
		if (reg == ZX201_REG_URX_IND_DATA0 &&
		    regs[ZX201_REG_URX_IND_CMD] >> 20 == ZX201_URX_MEM_TCONT)
			urx_tcont[regs[ZX201_REG_URX_IND_CMD] & 0xfffU] = val;
		if (reg == ZX201_REG_DBA_BWMDAT0 &&
		    (regs[ZX201_REG_DBA_BWMCMD] >> 20) <= 1U) {
			unsigned int idx = regs[ZX201_REG_DBA_BWMCMD] & 0xfffffU;

			if (idx < sizeof(bwm_cap) / sizeof(bwm_cap[0])) {
				bwm_cap[idx].hi = regs[ZX201_REG_DBA_BWMDAT1];
				bwm_cap[idx].lo = val;
				if (idx + 1U > bwm_cap_n)
					bwm_cap_n = idx + 1U;
			}
		}
		if (counters && reg == ZX201_REG_URX_IND_CMD && val >> 20 == 0x100U)
			count_read(&cnt_up[val & 0xfffffU], ZX201_REG_URX_IND_DATA0);
		else if (counters && reg == ZX201_REG_DTX_IND_CMD && val >> 20 == 0x103U)
			count_read(&cnt_down[val & 0xfffffU], ZX201_REG_DTX_IND_DATA0);
		return 0;
	}
	if (counters && cnt_reads == cnt_stuck &&
	    (reg == ZX201_REG_URX_IND_STA || reg == ZX201_REG_DTX_IND_STA)) {
		r->result_le = 0;
		return 0;
	}
	switch (reg) {
	case ZX201_REG_DTX_IND_STA:
	case ZX201_REG_URX_IND_STA:
	case ZX201_REG_URSM_IND_STA:
	case ZX201_REG_DBA_BWMST:
	case ZX201_REG_INNER_LINK:
		val = 1U;
		break;
	case ZX201_REG_CHIP_ID:
		val = chip_id;
		break;
	case ZX201_REG_DBA_CHS:		/* sn_end, tbl_ack, ch_sel */
		val = 7U;
		break;
	case ZX201_REG_DBA_CPU_CTRL:	/* sn_start: the window is taken at once */
		val = regs[reg] & ~ZX201_DBA_CPU_SN_START;
		break;
	case ZX201_REG_DBA_EOM_EOF_CNT:	/* a map every 500 us */
		val = (uint32_t)(now_us / 500) << 16;
		break;
	case ZX201_REG_DBA_CBAC:	/* ready, and the commit is done at once */
		val = (regs[reg] & ~(1U << 8)) | 1U << 16;
		break;
	case ZX201_REG_URX_IND_DATA0:
		val = !counters && regs[ZX201_REG_URX_IND_CMD] & ZX201_URX_IND_RD ? urx_read() : regs[reg];
		break;
	case ZX201_REG_UPPPFDTS:
		val = ploamu();
		break;
	case ZX201_REG_UGTC_BURST_CNT:
		val = sop << 16;
		break;
	case ZX201_REG_URX_BIP_ERR:
		val = bip & 0xffffffU;
		break;
	default:
		val = regs[reg];
	}
	r->result_le = htole32(val);
	return 0;
}

/* The slave's answer; one in eight gets through from a bad one */
static ssize_t sim_send(int fd, const void *buf, size_t n, int flags)
{
	struct zx201_omci_frame f;

	(void)fd;
	(void)flags;
	assert(n == sizeof(f));
	memcpy(&f, buf, n);
	if (fail_send_me && ntohs(f.me_class_be) == fail_send_me) {
		failed_send = f;
		fail_send_me = 0;
		errno = ENOBUFS;
		return -1;
	}
	for (int i = 0; i < 2; i++) {
		if (sl[i].st != 5U || sl[i].cut || ntohs(f.gem_be) != sl[i].id)
			continue;
		if (sl[i].hung)
			break;
		if (sl[i].mute_me && ntohs(f.me_class_be) == sl[i].mute_me)
			break;
		rnd ^= rnd << 13;
		rnd ^= rnd >> 17;
		rnd ^= rnd << 5;
		if (is_bad(&sl[i]) && rnd % 8U)
			break;
		assert(rxn < 64U);
		memset(f.content, 0, sizeof(f.content));
		if ((f.msg_type & 0x1fU) == 9U && ntohs(f.me_class_be) == 65530U) {
			f.content[1] = 0x40U;
			memcpy(&f.content[3], FTTR_CT_FTTR_LOID, sizeof(FTTR_CT_FTTR_LOID));
		} else {
			f.content[3] = sl[i].sync;
		}
		if ((f.msg_type & 0x1fU) == 15U)
			sl[i].resets++;
		if ((f.msg_type & 0x1fU) == 9U && ntohs(f.me_class_be) == 268U)
			f.content[0] = sl[i].gem_res;
		f.msg_type = 0x20U | (f.msg_type & 0x1fU);
		rxq[rxn++] = f;
		break;
	}
	return (ssize_t)n;
}

static ssize_t sim_recv(int fd, void *buf, size_t n, int flags)
{
	(void)fd;
	(void)flags;
	if (!rxn) {
		errno = EAGAIN;
		return -1;
	}
	memcpy(buf, &rxq[0], n);
	memmove(&rxq[0], &rxq[1], --rxn * sizeof(rxq[0]));
	return (ssize_t)n;
}

/* The other files */
void fttr_sync_datapath_sysfs(struct fttr_ctx *c, bool force) { (void)c; (void)force; }
void fttr_flush_onu_datapath(uint8_t onu_id) { (void)onu_id; }
static bool cure_mute_on_relight;
void fttr_schedule_relight(struct fttr_ctx *c, int ms)
{
	(void)c;
	(void)ms;
	laser_restarts++;
	if (cure_mute_on_relight) {
		cure_mute_on_relight = false;
		sl[0].mute_me = 0U;
		sl[0].sync = 1U;
	}
}
double ux3326_sample_burst_rssi_dbm(struct fttr_ctx *c) { (void)c; return -20.0; }
enum fttr_bob_chip ux3326_detect_chip(void) { return 0; }

/* The timers of zte_fttrd.c; true once slave 1 is provisioned */
static bool run(int sec, bool stop)
{
	const int64_t end = now_us + sec * 1000000LL;
	int64_t poll = now_us, prov = now_us;
	static int64_t los;

	while (now_us < end) {
		sim_usleep(10000);
		omci_olt_handle_rx(&ctx);
		if (now_us >= los || now_us < los - 1000000) {
			zx201_olt_los_tick(&ctx);
			los = now_us + FTTR_LOS_SCAN_MS * 1000;
		}
		if (now_us >= prov) {
			(void)omci_olt_provision_tick(&ctx);
			prov = now_us + 250000;
		}
		if (now_us >= poll) {
			bool ranging = false;

			if (ctx.relight_pending)
				zx201_olt_relight_complete(&ctx);
			(void)zx201_olt_poll_ploam_and_ranging(&ctx);
			for (int i = 0; i < FTTR_MAX_ONUS; i++)
				ranging |= ctx.onus[i].present &&
					   ctx.onus[i].state == ONU_STATE_O4_RANGING;
			poll = now_us + (ranging ? 150000 : 2000000);
		}
		if (stop && ctx.onus[1].present && ctx.onus[1].online &&
		    ctx.onus[1].state == ONU_STATE_OMCI_SYNCED)
			return true;
	}
	return false;
}

static void start(uint8_t loid_mode, unsigned int bad)
{
	const struct fttr_loid_opts lo = {
		.auth = loid_mode == FTTR_LOID_ONLY ? "loid" : NULL
	};

	memset(&ctx, 0, sizeof(ctx));
	memset(sl, 0, sizeof(sl));
	memset(regs, 0, sizeof(regs));
	rxn = 0;
	laser_restarts = 0;
	now_us = 1000000000;
	rnd = 1;
	for (int i = 0; i < 2; i++) {
		sl[i].st = 3;
		memcpy(sl[i].sn, "TEST\0\0\0", 8);
		sl[i].sn[7] = (uint8_t)(i + 1);
		sl[i].sync = 1U;
	}
	assert(!fttr_loid_parse_cfg(&ctx.cfg, &lo));
	assert(ctx.cfg.loid_mode == loid_mode);
	ctx.cfg.enabled = true;
	ctx.cfg.auto_auth = true;
	ctx.bosa.calibrated = true;
	ctx.hw_ready = true;
	ctx.laser_on = true;
	ctx.urx_2x = true;
	ctx.urx_prof = FTTR_URX_STOCK;
	sl[0].here = true;
	run(100, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);
	sl[1].bad = bad;
	sl[1].here = true;
}

static void test_cured(uint8_t mode, bool quiet, int within)
{
	int64_t t0;

	start(mode, 1);
	sl[1].quiet = quiet;
	t0 = now_us;
	assert(run(within, true));
	printf("mode %u%s: in service %lld s after it came up, %u registrations\n", mode,
	       quiet ? ", no BIP errors" : "", (long long)(now_us - t0) / 1000000, sl[1].regs);
	assert(sl[1].regs == 2U && sl[0].regs == 1U && !laser_restarts);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && !ctx.onus[1].reregs);
}

static void test_onu_stats(void)
{
	struct zx201_onu_stats s;

	start(FTTR_LOID_LEGACY, 0);
	counters = true;
	cnt_stuck = 0;
	ctx.urx_ind_ok = false;
	assert(zx201_olt_onu_stats(&ctx, 0, &s) == -EOPNOTSUPP);
	ctx.urx_ind_ok = true;
	assert(zx201_olt_onu_stats(&ctx, FTTR_MAX_ONUS, &s) == -EINVAL);
	assert(zx201_olt_onu_stats(&ctx, 5, &s) == -ENOENT);

	for (unsigned int id = 0; id < FTTR_MAX_ONUS; id++) {
		ctx.onus[id].present = ctx.onus[id].online = true;
		ctx.onus[id].onu_id = (uint8_t)id;
		for (uint32_t i = 0; i < 24U; i++)
			cnt_up[id * 24U + i] = (id + 1U) << 16 | i;
		cnt_down[id * 2U] = 1000U + id;
		cnt_down[id * 2U + 1U] = 2000U + id;
		assert(!zx201_olt_onu_stats(&ctx, id, &s));
		assert(s.up_ploam_valid == (id + 1U) << 16 && s.up_ploam_errors % 65536U == 1U);
		assert(s.up_ploam_fifo_full % 65536U == 2U && s.up_fec_error_blocks % 65536U == 5U);
		assert(s.up_fec_error_bits % 65536U == 6U && s.up_fec_corrected_blocks % 65536U == 7U);
		assert(s.up_fec_code_blocks % 65536U == 8U && s.up_gem_bytes % 65536U == 16U);
		assert(s.up_burst_detected == id + 1U && s.up_burst_lost == 12U);
		assert(s.up_bip_errors == ((id + 1U) << 16 | 13U));
		assert(s.up_gem_ogsl == id + 1U && s.up_gem_ocg == 15U);
		assert(s.down_gem_frames == 1000U + id && s.down_payload_bytes == 2000U + id);
		assert(!zx201_olt_onu_stats(&ctx, id, &s) && !s.up_gem_bytes && !s.up_burst_lost);
	}

	/* Shared with the DBA watchdog: neither side loses bursts to the other */
	ctx.dba_hw = true;
	zx201_burst_tick(&ctx);
	cnt_up[12] = 70U << 16 | 3U;
	zx201_burst_tick(&ctx);
	assert(ctx.onus[0].burst_det_delta == 70U);
	cnt_up[12] = 5U << 16 | 1U;
	assert(!zx201_olt_onu_stats(&ctx, 0, &s) && s.up_burst_detected == 75U && s.up_burst_lost == 4U);
	zx201_burst_tick(&ctx);
	assert(ctx.onus[0].burst_det_delta == 5U);

	/* What ranging left behind does not count, with or without the watchdog */
	for (int hw = 0; hw < 2; hw++) {
		ctx.dba_hw = hw;
		cnt_up[12] = 9U << 16 | 2U;
		cnt_up[13] = 3U;
		zx201_onu_burst_reset(&ctx, &ctx.onus[0]);
		assert(!zx201_olt_onu_stats(&ctx, 0, &s));
		assert(!s.up_burst_detected && !s.up_burst_lost && !s.up_bip_errors);
	}

	/* Any read that does not complete fails the call */
	for (unsigned int n = 1; n <= 13U; n++) {
		cnt_reads = 0;
		cnt_stuck = n;
		memset(&s, 0x55, sizeof(s));
		assert(zx201_olt_onu_stats(&ctx, 0, &s) == -EIO && cnt_reads == n);
		assert(s.up_ploam_valid == 0x55555555U);
	}
	counters = false;
	printf("onu_stats: %u slaves\n", FTTR_MAX_ONUS);
}

/* Never gets better: FTTR_REREG_MAX tries, the other one is left alone */
static void test_cap(void)
{
	start(FTTR_LOID_LEGACY, 1000);
	assert(!run(3600, true));
	printf("never cured: %u registrations in an hour, %u asked for\n",
	       sl[1].regs, ctx.onus[1].reregs);
	assert(ctx.onus[1].reregs == FTTR_REREG_MAX);
	assert(sl[0].regs == 1U && !laser_restarts);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);
}

/*
 * Its own answers all get through; it only never answers one request the
 * service depends on, and stays in O5 with the service open. Not this case,
 * whatever the receiver counts for the other slave.
 */
static void test_mute_me(int noise)
{
	start(FTTR_LOID_LEGACY, 0);
	sl[1].mute_me = 266;
	run(3, false);
	assert(sl[1].st == 5U);
	sl[0].noisy = true;
	assert(!run(noise, true));
	sl[0].noisy = false;
	assert(!run(3600 - noise, true));
	printf("ME unanswered, %d s of errors from the other slave: %u registration(s), %u run(s) timed out\n",
	       noise, sl[1].regs, ctx.onus[1].omci_timeouts);
	assert(ctx.onus[1].omci_timeouts >= FTTR_REREG_TIMEOUTS);
	assert(sl[1].regs == 1U && sl[0].regs == 1U && !laser_restarts);
}

/* Answers were lost while it was in service, but no longer when its runs fail */
static void test_loss_over(void)
{
	start(FTTR_LOID_LEGACY, 0);
	assert(run(60, true));
	sl[1].bad = 1;
	run(60, false);
	assert(ctx.onus[1].online && ctx.onus[1].omci_loss >= FTTR_REREG_LOSS);
	sl[1].bad = 0;
	run(60, false);
	assert(!ctx.onus[1].omci_loss);
	sl[1].mute_me = 266;
	sl[1].sync = 0;
	run(3600, false);
	assert(ctx.onus[1].state == ONU_STATE_O5_OPERATION);
	assert(ctx.onus[1].omci_timeouts >= FTTR_REREG_TIMEOUTS);
	assert(sl[1].regs == 1U && sl[0].regs == 1U && !laser_restarts);
}

/* A slave that never counts its MIB data sync: provisioned once, unless its
 * GEM port is gone. That one is provisioned again, but not for ever.
 */
static void test_no_sync_count(void)
{
	start(FTTR_LOID_LEGACY, 0);
	sl[1].sync = 0;
	run(600, false);
	assert(ctx.onus[1].state == ONU_STATE_OMCI_SYNCED && sl[1].resets == 1U);
	assert(ctx.onus[1].mib_zero_logged && !ctx.onus[1].prov_tries);
	sl[1].gem_res = 2;		/* not supported: says nothing */
	run(600, false);
	assert(sl[1].resets == 1U);
	sl[1].gem_res = 5;		/* unknown instance */
	for (int i = 0; i < 600 && sl[1].resets == 1U; i++)
		run(1, false);
	assert(sl[1].resets == 2U);
	sl[1].gem_res = 0;
	run(600, false);
	assert(ctx.onus[1].state == ONU_STATE_OMCI_SYNCED && sl[1].resets == 2U);
	sl[1].gem_res = 5;
	run(3600, false);
	assert(sl[1].resets == 2U + FTTR_OMCI_MAX_TRIES);
	/* One that does count is still repaired at once */
	sl[1].gem_res = 0;
	sl[1].sync = 1;
	run(60, false);
	sl[1].sync = 0;
	run(10, false);
	assert(sl[1].resets == 3U + FTTR_OMCI_MAX_TRIES);
	assert(sl[1].regs == 1U && sl[0].regs == 1U && sl[0].resets == 1U && !laser_restarts);
	printf("no MIB data sync count: passed\n");
}

/* What counts as a timed-out run of the LOID check */
static void test_auth_timeouts(void)
{
	struct fttr_onu *o = &ctx.onus[1];

	/* LOID ME given: a refusal is an answer */
	start(FTTR_LOID_ONLY, 0);
	ctx.cfg.loid_me = FTTR_LOID_ME_ITU;
	run(120, false);
	assert(o->online && o->auth_state == FTTR_AUTH_REJECTED && !o->omci_timeouts);
	sl[1].mute_me = fttr_loid_me_class(FTTR_LOID_ME_ITU);
	run(1200, false);
	assert(o->auth_state == FTTR_AUTH_REJECTED && o->omci_timeouts >= FTTR_REREG_TIMEOUTS);
	assert(!o->omci_loss && sl[1].regs == 1U);
}

static void prov_begin(bool auth)
{
	struct fttr_onu *o = &ctx.onus[0];

	o->state = ONU_STATE_O5_OPERATION;
	fttr_onu_auth_reset(&ctx, o);
	assert(!o->auth_lost && !o->prov_resends && !o->prov_sent);
	if (auth)
		omci_olt_auth_start(&ctx, o);
	else
		assert(!omci_olt_provision_onu(&ctx, o));
	assert(o->prov_phase == (auth ? OMCI_PROV_OLTG : OMCI_PROV_RESET));
}

/* MIB reset and the OLT-G Set of the LOID check have the slow timer. */
static void prov_start(bool auth, bool fail)
{
	start(auth ? FTTR_LOID_ONLY : FTTR_LOID_LEGACY, 0);
	omci_olt_handle_rx(&ctx);
	if (fail)
		fail_send_me = auth ? 131U : 2U;
	prov_begin(auth);
	assert(!fail_send_me && rxn == !fail && ctx.onus[0].prov_sent == !fail);
}

static void prov_wait(unsigned int ms)
{
	const int64_t last = ctx.onus[0].prov_sent_ms;

	sim_usleep((ms - 1U) * 1000U);
	assert(omci_olt_provision_tick(&ctx) && ctx.onus[0].prov_sent_ms == last);
	sim_usleep(1000U);
	(void)omci_olt_provision_tick(&ctx);
}

/* Even a matching success cannot acknowledge a request never sent. */
static void unsent_reply(void)
{
	struct fttr_onu *o = &ctx.onus[0];
	const uint8_t phase = o->prov_phase;
	const uint16_t tid = o->prov_tid;
	struct zx201_omci_frame f = failed_send;
	const uint64_t matches = ctx.omci_rx.provision_matches;

	assert(!rxn && ntohs(f.tc_id_be) == tid);
	f.msg_type = 0x20U | (f.msg_type & 0x1fU);
	memset(f.content, 0, sizeof(f.content));
	rxq[rxn++] = f;
	omci_olt_handle_rx(&ctx);
	assert(o->prov_tid == tid && o->prov_phase == phase && !rxn);
	assert(ctx.omci_rx.provision_matches == matches);
}

static void fail_resends(uint16_t me, unsigned int ms)
{
	struct fttr_onu *o = &ctx.onus[0];
	const uint16_t tid = o->prov_tid;

	for (unsigned int i = 1; i <= OMCI_RESENDS; i++) {
		fail_send_me = me;
		prov_wait(ms);
		assert(!fail_send_me && !rxn && o->prov_resends == i && o->prov_tid == tid);
	}
	prov_wait(ms);
}

static void test_prov_send_error(void)
{
	struct fttr_onu *o = &ctx.onus[0];

	for (int auth = 0; auth <= 1; auth++) {
		const uint16_t me = auth ? 131U : 2U;

		/* First send failed, delayed answer after a failed resend,
		 * then two actual sends separated by a failed resend.
		 */
		for (int k = 0; k < 3; k++) {
			prov_start(auth, k == 0);
			const uint16_t tid = o->prov_tid;
			if (!k)
				unsent_reply();
			else
				fail_send_me = me;
			prov_wait(OMCI_TIMEOUT_SLOW_MS);
			assert(!fail_send_me && rxn == 1U && o->prov_resends == 1U);
			if (k == 2) {
				rxn--;	/* drop the first reply */
				prov_wait(OMCI_TIMEOUT_SLOW_MS);
				assert(rxn == 1U && o->prov_resends == 2U);
			}
			assert(o->prov_tid == tid && ntohs(rxq[0].tc_id_be) == tid);
			assert(o->prov_sent == (k == 2 ? 2U : 1U));
			const uint64_t matches = ctx.omci_rx.provision_matches;
			sl[0].hung = true; /* stop after the first reply */
			omci_olt_handle_rx(&ctx);
			assert(ctx.omci_rx.provision_matches == matches + 1U);
			assert(o->prov_phase == (auth ? OMCI_PROV_AUTH_LOID : OMCI_PROV_UPLOAD));
			assert(!o->prov_resends && o->prov_tid != tid && o->omci_loss == (k == 2));
		}

		/* Even an invalid descriptor must reserve a new ID. Once
		 * the retry is in flight an old matching reply can still arrive.
		 */
		prov_start(auth, false);
		const struct zx201_omci_frame late = rxq[--rxn];
		const int fd = ctx.omci_sock;
		ctx.omci_sock = -1;
		prov_begin(auth);
		ctx.omci_sock = fd;
		const uint16_t reserved = o->prov_tid;
		assert(!o->prov_sent && !rxn && reserved != ntohs(late.tc_id_be));
		prov_wait(OMCI_TIMEOUT_SLOW_MS);
		assert(rxn == 1U && ntohs(rxq[0].tc_id_be) == reserved);
		omci_prov_reply(&ctx, o, &late);
		assert(o->prov_tid == reserved && o->prov_resends == 1U && rxn == 1U);
		sl[0].hung = true;
		omci_olt_handle_rx(&ctx);
		assert(o->prov_tid != reserved && !o->omci_loss);

		/* Exhaust the same retry budget, with zero or one actual send.
		 * Only the latter can take us up to the re-registration limit.
		 */
		for (int sent = 0; sent <= 1; sent++) {
			prov_start(auth, !sent);
			o->omci_timeouts = FTTR_REREG_TIMEOUTS - 1U;
			o->omci_loss = FTTR_REREG_LOSS;
			if (sent)
				rxn--;
			fail_resends(me, OMCI_TIMEOUT_SLOW_MS);
			assert(!o->prov_phase && o->omci_loss == FTTR_REREG_LOSS);
			assert(o->omci_timeouts == FTTR_REREG_TIMEOUTS - 1U + sent);
			assert(fttr_rereg_due(o, fttr_mono_sec()) == sent);
			if (auth) {
				assert(o->auth_lost == sent && o->auth_state == FTTR_AUTH_REJECTED);
				assert(!fttr_onu_service_open(&ctx, o) && o->auth_retry_mono > fttr_mono_sec());
			}
		}
	}

	printf("OMCI provisioning send errors: passed\n");
}

static void test_config_send_error(void)
{
	struct fttr_onu *o = &ctx.onus[0];

	/* A local upload failure still selects the defaults. A mandatory
	 * T-CONT Set must stop the run, an optional management probe must not.
	 */
	for (int opt = 0; opt <= 1; opt++) {
		const uint16_t me = opt ? FTTR_ZWRT_ME : 262U;

		prov_start(false, false);
		o->omci_mgmt_vid = 10U;
		fail_send_me = 2U;
		omci_olt_handle_rx(&ctx);
		assert(o->prov_phase == OMCI_PROV_UPLOAD && !o->prov_sent);
		fail_resends(2U, OMCI_TIMEOUT_SLOW_MS);
		assert(o->prov_phase == OMCI_PROV_CONFIG && o->prov_sent == 1U);
		fail_send_me = me;
		omci_olt_handle_rx(&ctx);
		assert(o->prov_phase == OMCI_PROV_CONFIG && !o->prov_sent);
		fail_resends(me, OMCI_TIMEOUT_MS);
		assert(!o->prov_phase && !o->omci_timeouts && !o->omci_loss);
		assert(o->state == (opt ? ONU_STATE_OMCI_SYNCED : ONU_STATE_O5_OPERATION));
		if (opt) {
			/* An unsent probe cannot identify a stock slave. Keep the
			 * service up on a management VLAN change all the same.
			 */
			assert(o->omci_zwrt_done && !o->omci_zwrt_known);
			assert(o->omci_mgmt_state == FTTR_MGMT_FAILED);
			o->omci_has_iphost = true;
			ctx.cfg.mgmt_enabled = true;
			ctx.cfg.mgmt_vid = 12U;
			assert(o->omci_mgmt_vid == 10U && fttr_onu_service_open(&ctx, o));
			omci_olt_mgmt_changed(&ctx);
			assert(o->state == ONU_STATE_OMCI_SYNCED && !o->prov_phase && !rxn);
			assert(!strcmp(omci_olt_mgmt_state_name(&ctx, o), "failed"));

			/* A prior identification also survives an unsent probe. */
			o->omci_zwrt_known = true;
			omci_zwrt_probe_done(o, NULL);
			assert(!o->omci_zwrt_last && o->omci_mgmt_state == FTTR_MGMT_STOCK);
			o->omci_zwrt_last = true;
			o->omci_zwrt_last_caps = FTTR_ZWRT_CAP_MGMT;
			omci_zwrt_probe_done(o, NULL);
			assert(o->omci_zwrt_last && o->omci_zwrt_last_caps == FTTR_ZWRT_CAP_MGMT);
			assert(!o->omci_is_zwrt && o->omci_mgmt_state == FTTR_MGMT_FAILED);
		}
	}

	printf("OMCI configuration send errors: passed\n");
}

static void test_auth_send_error(void)
{
	struct fttr_onu *o = &ctx.onus[0];

	/* A real timeout on the first ME survives a local error on the
	 * second. Neither is proof of an unsupported ME in accept_any.
	 */
	prov_start(true, false);
	ctx.cfg.loid_mode = FTTR_LOID_ANY;
	sl[0].mute_me = fttr_loid_me_class(FTTR_LOID_ME_CTC);
	omci_olt_handle_rx(&ctx);
	for (unsigned int i = 0; i < OMCI_RESENDS; i++)
		prov_wait(OMCI_TIMEOUT_MS);
	fail_send_me = fttr_loid_me_class(FTTR_LOID_ME_ITU);
	prov_wait(OMCI_TIMEOUT_MS);
	assert(o->auth_lost && !o->prov_sent && o->auth_try_me == FTTR_LOID_ME_ITU);
	fail_resends(fttr_loid_me_class(FTTR_LOID_ME_ITU), OMCI_TIMEOUT_MS);
	assert(!o->auth_unsupp && o->auth_state == FTTR_AUTH_REJECTED && o->omci_timeouts == 1U);
	assert(!fttr_onu_service_open(&ctx, o));

	/* A previous Get was sent, but the status Set was not. Keep the
	 * service closed and still follow the normal revoke path.
	 */
	prov_start(true, false);
	const struct zx201_omci_frame oltg = rxq[--rxn];
	omci_prov_reply(&ctx, o, &oltg);
	assert(o->prov_phase == OMCI_PROV_AUTH_LOID && rxn == 1U);
	fail_send_me = fttr_loid_me_class(FTTR_LOID_ME_CTC);
	omci_olt_handle_rx(&ctx);
	assert(o->prov_phase == OMCI_PROV_AUTH_SET && o->auth_set_val == 1U);
	unsent_reply();
	assert(!fttr_onu_service_open(&ctx, o));
	fail_resends(fttr_loid_me_class(FTTR_LOID_ME_CTC), OMCI_TIMEOUT_MS);
	assert(o->prov_phase == OMCI_PROV_AUTH_REVOKE && rxn == 1U);
	omci_olt_handle_rx(&ctx);
	assert(o->auth_state == FTTR_AUTH_REJECTED && !fttr_onu_service_open(&ctx, o));
	assert(!o->auth_lost && !o->omci_timeouts);
	printf("OMCI LOID send errors: passed\n");
}

static void test_poll_send_error(void)
{
	struct fttr_onu *o = &ctx.onus[0];

	start(FTTR_LOID_LEGACY, 0);
	omci_olt_handle_rx(&ctx);
	/* Zero, one and more than 255 unanswered Gets. A local error
	 * neither cancels a real loss nor adds one.
	 */
	for (unsigned int k = 0; k < 3; k++) {
		const unsigned int lost = k == 2 ? 256U : k;

		sl[0].mute_me = 2U;
		for (unsigned int i = 0; i < lost; i++) {
			o->telemetry_turn = 1U;
			assert(!omci_olt_poll_onu_telemetry(&ctx, o) && !rxn);
			sim_usleep(OMCI_TIMEOUT_MS * 1000U);
		}
		sl[0].mute_me = 0U;
		o->telemetry_turn = 1U;
		fail_send_me = 2U;
		assert(omci_olt_poll_onu_telemetry(&ctx, o) == -ENOBUFS);
		assert(!fail_send_me && !rxn && o->telemetry_turn == 2U);
		assert(o->sync_unanswered == (lost > 255U ? 255U : lost));
		o->telemetry_turn = 3U;
		assert(!omci_olt_poll_onu_telemetry(&ctx, o) && rxn == 1U);
		omci_olt_handle_rx(&ctx);
		assert(!o->sync_unanswered && o->omci_loss == (k == 2 ? FTTR_REREG_LOSS_CAP : lost));
	}
	printf("OMCI poll send error: passed\n");
}

static void test_due(void)
{
	const struct fttr_onu due = {
		.state = ONU_STATE_O5_OPERATION, .omci_loss = FTTR_REREG_LOSS,
		.omci_timeouts = FTTR_REREG_TIMEOUTS
	};
	struct fttr_onu o = due;

	assert(fttr_rereg_due(&o, 1000));
	o.state = ONU_STATE_OMCI_SYNCED;
	assert(!fttr_rereg_due(&o, 1000));
	o = due;
	o.prov_phase = 1;
	assert(!fttr_rereg_due(&o, 1000));
	/* No answer lost, or too few runs timed out: not this case */
	o = due;
	o.omci_loss--;
	assert(!fttr_rereg_due(&o, 1000));
	o = due;
	o.omci_timeouts--;
	assert(!fttr_rereg_due(&o, 1000));
	/* 60, 120, 240, 480 s apart, then no more */
	o = due;
	o.rereg_mono = 1000;
	for (o.reregs = 1; o.reregs < FTTR_REREG_MAX; o.reregs++) {
		assert(!fttr_rereg_due(&o, 1000 + (60LL << (o.reregs - 1)) - 1));
		assert(fttr_rereg_due(&o, 1000 + (60LL << (o.reregs - 1))));
	}
	assert(!fttr_rereg_due(&o, 1000000));
}

/* A lone slave whose OMCI stack wedges in O5: the laser is bounced and it
 * provisions again, without needing another slave in service.
 */
static void test_solo_omci_relock(void)
{
	start(FTTR_LOID_LEGACY, 0);
	sl[1].here = false;
	sl[0].sync = 0U;
	sl[0].mute_me = 266U;
	cure_mute_on_relight = true;
	run(120, false);
	printf("solo OMCI wedge: %u laser restart(s), state %u, timeouts %u\n",
	       laser_restarts, ctx.onus[0].state, ctx.onus[0].omci_timeouts);
	assert(laser_restarts == 1U);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);
	assert(ctx.onus[0].omci_relocks == 0U);
}

/* Permanently wedged lone slave must stop bouncing the laser after cap,
 * and a second synced slave must prevent laser relock altogether.
 */
static void test_solo_omci_relock_bounds(void)
{
	start(FTTR_LOID_LEGACY, 0);
	sl[1].here = false;
	sl[0].sync = 0U;
	sl[0].mute_me = 266U;
	cure_mute_on_relight = false;
	run(3600, false);
	printf("solo OMCI permanent wedge: %u laser restart(s), omci_relocks %u\n",
	       laser_restarts, ctx.onus[0].omci_relocks);
	assert(laser_restarts <= FTTR_MAX_RELOCKS);
	assert(ctx.onus[0].omci_relocks == FTTR_MAX_RELOCKS);

	/* Second slave in service: wedged slave must not bounce the laser */
	start(FTTR_LOID_LEGACY, 0);
	sl[0].sync = 0U;
	sl[0].mute_me = 266U;
	cure_mute_on_relight = false;
	run(600, false);
	printf("dual ONU (one synced, one wedged): %u laser restart(s)\n",
	       laser_restarts);
	assert(laser_restarts == 0U);
	assert(ctx.onus[1].state == ONU_STATE_OMCI_SYNCED);
}

/* The daemon start, the laser on; slaves come afterwards */
static void hw_start(bool native, uint8_t dba_mode)
{
	const struct fttr_loid_opts lo = { .auth = NULL };

	memset(&ctx, 0, sizeof(ctx));
	memset(sl, 0, sizeof(sl));
	memset(regs, 0, sizeof(regs));
	unlink(ZX201_DBA_SAVE);
	unlink(ZX201_DBA_GUARD);
	rxn = 0;
	laser_restarts = 0;
	frames_us = sop = bip = 0;
	now_us = 1000000000;
	rnd = 1;
	for (int i = 0; i < 2; i++) {
		sl[i].st = 3;
		memcpy(sl[i].sn, "TEST\0\0\0", 8);
		sl[i].sn[7] = (uint8_t)(i + 1);
		sl[i].sync = 1U;
	}
	regs[ZX201_REG_PON_SERDES_RATE] = native ? 0x62002200U : 0x60002200U;
	regs[ZX201_REG_GREG_XGPON_SEL] = 0x02000254U;
	regs[ZX201_REG_URX_PON_201] = 0x07f907ffU;
	regs[0x38] = 0x12345678U;	/* read path probe, for chip ID 0xffffffff */
	wlog_n = 0;
	sent_t3[0] = sent_t3[1] = sent_flags = 0;
	ctx.periph_fd = -1;
	ctx.omci_sock = 5;
	assert(!fttr_loid_parse_cfg(&ctx.cfg, &lo));
	ctx.cfg.enabled = true;
	ctx.cfg.auto_auth = true;
	ctx.cfg.urx_profile = urx_profile;
	ctx.native_auto = native_auto;
	ctx.cfg.dba_mode = dba_mode;
	ctx.cfg.drift_mode = FTTR_DRIFT_AUTO;
	ctx.cfg.drift_limit = FTTR_DRIFT_LIMIT;
	ctx.cfg.drift_interval_ms = FTTR_DRIFT_INTERVAL_MS;
	ctx.bosa.calibrated = true;
	assert(zx201_olt_hw_init(&ctx) == 0);
	assert(ctx.urx_2x == !native && ctx.urx_ind_ok);
	assert(ctx.dba_hw == (dba_mode == FTTR_DBA_HW));
	assert(zx201_olt_set_laser(&ctx, true) == 0);
}

/* Two slaves in service */
static void two_up(bool native, uint8_t dba_mode)
{
	hw_start(native, dba_mode);
	for (int i = 0; i < 2; i++) {
		sl[i].here = true;
		run(60, false);
		assert(ctx.onus[i].state == ONU_STATE_OMCI_SYNCED && sl[i].regs == 1U);
	}
}

static void board(uint32_t id, uint8_t set, uint8_t profile)
{
	chip_id = id;
	native_auto = set;
	urx_profile = profile;
}

/* The receiver registers in the order they were written, and the preambles */
static void check_set(bool native, const char *name, const uint32_t (*want)[2], unsigned int n,
		      uint8_t opt_ctrl, uint8_t t3_pre, uint8_t t3_ranged, uint8_t flags)
{
	unsigned int i = 0;

	hw_start(native, FTTR_DBA_STATIC);
	assert(!strcmp(zx201_native_profile(&ctx), name));
	assert(regs[ZX201_REG_OPT_CTRL_CFG] == opt_ctrl);
	assert(sent_t3[0] == t3_pre && sent_t3[1] == t3_ranged && sent_flags == flags);
	while (i < wlog_n && wlog[i].reg != ZX201_REG_URX_TRDIS)
		i++;
	assert(i + n + 1U < wlog_n);
	for (unsigned int k = 0; k < n; k++) {
		if (wlog[i + 1U + k].reg == want[k][0] && wlog[i + 1U + k].val == want[k][1])
			continue;
		printf("%s, write %u: 0x%06x = 0x%08x, not 0x%06x = 0x%08x\n", name, k,
		       wlog[i + 1U + k].reg, wlog[i + 1U + k].val, want[k][0], want[k][1]);
		assert(0);
	}
	assert(wlog[i + 1U + n].reg == ZX201_REG_ROGUE_CFG0);
}

static void test_receivers(void)
{
	static const uint32_t g7615v2[][2] = {
		{ 0x030223U, 0x2fab5983U }, { 0x030222U, 0x00000344U }, { 0x03022fU, 1U },
		{ 0x030221U, 0x0000010cU }, { 0x03028bU, 0x00010400U }, { 0x030224U, 0x3f173019U },
		{ 0x030225U, 0x962ca337U }, { 0x03022dU, 0x40000000U }, { 0x03004aU, 0x02000f54U },
		{ 0x030224U, 0x3f173019U }, { 0x030290U, 0x000d0034U }, { 0x030291U, 0x0000142fU },
		{ 0x030225U, 0x962ca337U }, { 0x030251U, 0x07fd07ffU },
	};
	static const uint32_t stock[][2] = {
		{ 0x030223U, 0x2fab5983U }, { 0x030251U, 0x07f907ffU }, { 0x030290U, 0U },
		{ 0x030291U, 0U }, { 0x030222U, 0x00000344U }, { 0x03022fU, 1U },
		{ 0x030221U, 0x0000010cU }, { 0x03028bU, 0x00010400U }, { 0x030224U, 0x00041f1bU },
		{ 0x030225U, 0xa62c9937U }, { 0x03022dU, 0x40000000U }, { 0x03021bU, 0x00007f80U },
		{ 0x03004aU, 0x02000354U }, { 0x030ad4U, 0x31013100U },
	};
	static const uint32_t legacy[][2] = {
		{ 0x030221U, 0x000010eeU }, { 0x030223U, 0x2fab5983U }, { 0x03004aU, 0x02000e54U },
		{ 0x03022fU, 0U }, { 0x030224U, 0x3f173019U }, { 0x030290U, 0x000d0034U },
		{ 0x030291U, 0x0000142fU }, { 0x030225U, 0x142ca637U }, { 0x030251U, 0x07fd07ffU },
	};
	static const uint32_t rx2x[][2] = {
		{ 0x030223U, 0x2fab5983U }, { 0x03004aU, 0x00000f54U },
		{ ZX201_REG_URX_DEL_CFG1, 0x2fab5983U }, { 0x030222U, 0x00000344U }, { 0x03022fU, 1U },
		{ 0x030221U, 0x0000010cU }, { 0x03028bU, 0x00010400U }, { 0x030224U, 0x301d211dU },
		{ 0x030225U, 0xa62e9939U }, { 0x03022dU, 0x40000000U }, { 0x030290U, 0x000d0039U },
		{ 0x030291U, 0x0000142eU }, { ZX201_REG_URX_BCDR_SETCFG, 0x00001430U },
		{ 0x030225U, 0xa62e9939U }, { 0x030251U, 0x07fd07ffU }, { ZX201_REG_URX_AES_SM4, 0U },
		{ 0x030ad4U, 0x31013100U }, { 0x030adcU, 0x51014200U },
	};
	static const uint8_t sets[] = { FTTR_NATIVE_LEGACY, FTTR_NATIVE_STOCK, FTTR_NATIVE_G7615V2 };
#define CHECK(native, name, set, ...) \
	check_set(native, name, set, sizeof(set) / sizeof(set[0]), __VA_ARGS__)

	for (unsigned int i = 0; i < sizeof(sets); i++) {
		/* 'auto' goes by the board, the other two do not */
		board(0xffffffffU, sets[i], FTTR_URX_AUTO);
		if (sets[i] == FTTR_NATIVE_G7615V2)
			CHECK(true, "g7615v2", g7615v2, 0x08U, 0x77U, 0x11U, 0x20U);
		else if (sets[i] == FTTR_NATIVE_STOCK)
			CHECK(true, "stock", stock, 0x08U, 0x77U, 0x11U, 0x20U);
		else
			CHECK(true, "legacy", legacy, 0x0bU, 0x77U, 0x77U, 0U);
		board(0xffffffffU, sets[i], FTTR_URX_STOCK);
		CHECK(true, "stock", stock, 0x08U, 0x77U, 0x11U, 0x20U);
		board(0xffffffffU, sets[i], FTTR_URX_LEGACY);
		CHECK(true, "legacy", legacy, 0x0bU, 0x77U, 0x77U, 0U);
		/* Another chip ID, and a 2x receiver whatever its chip ID is */
		board(0x201d0000U, sets[i], FTTR_URX_AUTO);
		CHECK(true, "legacy", legacy, 0x0bU, 0x77U, 0x77U, 0U);
		CHECK(false, "legacy", rx2x, 0x08U, 0x77U, 0x11U, 0x20U);
		board(0xffffffffU, sets[i], FTTR_URX_AUTO);
		CHECK(false, "legacy", rx2x, 0x08U, 0x77U, 0x11U, 0x20U);
	}
#undef CHECK
	/* The RSSI trigger of a slave with ONU-ID 1 */
	for (unsigned int i = 0; i <= sizeof(sets); i++) {
		board(0xffffffffU, i ? sets[i - 1U] : FTTR_NATIVE_G7615V2, FTTR_URX_AUTO);
		two_up(i, FTTR_DBA_STATIC);
		assert(ctx.onus[1].onu_id == 1U);
		assert(regs[ZX201_REG_RSSI_TRIG] ==
		       (ctx.native_set == FTTR_NATIVE_G7615V2 ? 0xc001112bU : 0xc100012bU));
	}
	board(0x201d0000U, FTTR_NATIVE_LEGACY, FTTR_URX_AUTO);
	printf("receiver setups: passed\n");
}

/* Seconds until a slave is taken offline */
static int offline_after(int i, int max)
{
	const int64_t t0 = now_us;

	while (ctx.onus[i].online && now_us < t0 + max * 1000000LL)
		run(1, false);
	return (int)((now_us - t0) / 1000000);
}

static void gasp(int i)
{
	if (regs[ZX201_REG_URX_RXCFG] & 1U << 8)
		regs[ZX201_REG_URX_GASP] |= 1U << sl[i].id;
	else
		sl[i].gasp = true;
	run(2, false);
	assert(!sl[i].gasp && !regs[ZX201_REG_URX_GASP]);
}

static void test_no_light(bool native, uint8_t dba_mode)
{
	const bool hw = dba_mode == FTTR_DBA_HW;
	int t, t2;

	/* One of two: gone in seconds, the other one stays, back on its own */
	two_up(native, dba_mode);
	sl[1].cut = true;
	t = offline_after(1, 60);
	assert(t >= 5 && t <= 9 && ctx.onus[1].offline_why == FTTR_OFFLINE_SILENT);
	run(60, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && sl[0].regs == 1U);
	sl[1].cut = false;
	sl[1].st = 3;
	run(60, false);
	assert(ctx.onus[1].state == ONU_STATE_OMCI_SYNCED && sl[1].regs == 2U);
	assert(ctx.onus[1].offline_why == FTTR_OFFLINE_OTHER && !laser_restarts);

	/* Light away for up to 3 s at a time, or the alarm bits while bursts or
	 * only answers still arrive: it stays
	 */
	for (int n = 0; n < 40; n++) {
		sl[1].cut = true;
		run(1 + n % 3, false);
		sl[1].cut = false;
		run(1, false);
	}
	sl[1].alm = ZX201_URX_ALARM_LOSI | ZX201_URX_ALARM_LOFI;
	run(120, false);
	assert(ctx.onus[1].online && sl[1].regs == 2U);
	sl[1].alm = 0;
	run(5, false);

	/* A dying gasp alone changes nothing; followed by silence it is the reason */
	gasp(1);
	run(60, false);
	assert(ctx.onus[1].online && ctx.onus[1].gasp_mono);
	sl[1].cut = true;
	(void)offline_after(1, 60);
	assert(!ctx.onus[1].online && ctx.onus[1].offline_why == FTTR_OFFLINE_SILENT);
	sl[1].cut = false;
	sl[1].st = 3;
	run(60, false);
	assert(ctx.onus[1].online && !ctx.onus[1].gasp_mono);
	sl[1].cut = true;
	gasp(1);
	(void)offline_after(1, 60);
	assert(!ctx.onus[1].online && ctx.onus[1].offline_why == FTTR_OFFLINE_POWER);
	assert(ctx.onus[0].online && sl[0].regs == 1U && !laser_restarts && !ctx.dba_fallbacks);

	/* The last one */
	sl[0].cut = true;
	t2 = offline_after(0, 60);
	assert(t2 >= 5 && t2 <= 9);

	/* Both together: with the hardware DBA the watchdog judges first */
	two_up(native, dba_mode);
	sl[0].cut = sl[1].cut = true;
	t2 = offline_after(0, 60);
	assert(t2 >= 5 && t2 <= 20 && ctx.dba_fallbacks == hw);
	run(3, false);
	assert(!ctx.onus[1].online);

	/* Never seen without the alarm (a word that does not work), and the
	 * laser off for a moment: as before
	 */
	two_up(native, dba_mode);
	ctx.onus[1].los_armed = false;
	sl[1].cut = true;
	run(8, false);
	assert(ctx.onus[1].online);
	assert(ctx.onus[0].los_armed);
	assert(!zx201_olt_set_laser(&ctx, false) && !ctx.onus[0].los_armed);
	printf("no light, %s receiver, %s DBA: offline after %d s\n",
	       native ? "native" : "2x", hw ? "hardware" : "static", t);
}

/* Its software hangs, or its bursts are never counted: offline as before, but
 * the reason is not "no light"
 */
static void test_hung(bool native, uint8_t dba_mode)
{
	int t;

	two_up(native, dba_mode);
	sl[1].hung = true;
	t = offline_after(1, 60);
	assert(t >= 29 && t <= 35 && ctx.onus[1].offline_why == FTTR_OFFLINE_OTHER);

	/* A dying gasp, but it keeps sending: not the power either */
	two_up(native, dba_mode);
	gasp(1);
	sl[1].hung = true;
	(void)offline_after(1, 60);
	assert(!ctx.onus[1].online && ctx.onus[1].offline_why == FTTR_OFFLINE_OTHER);

	/* No light, without the alarm word: the counter tells */
	two_up(native, dba_mode);
	ctx.onus[1].los_armed = false;
	sl[1].cut = true;
	(void)offline_after(1, 60);
	assert(!ctx.onus[1].online && ctx.onus[1].offline_why == FTTR_OFFLINE_SILENT);

	assert(!laser_restarts);

	/* The only slave hangs in service: offline as before, the laser stays
	 * on. It registers again but still answers no OMCI: now the laser is
	 * restarted, up to the cap. "No light" is never the reason.
	 */
	hw_start(native, dba_mode);
	sl[0].here = true;
	run(60, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);
	sl[0].hung = true;
	(void)offline_after(0, 60);
	assert(!ctx.onus[0].online && !laser_restarts);
	assert(ctx.onus[0].offline_why == FTTR_OFFLINE_OTHER);
	for (int i = 0; i < 3600; i++) {
		run(1, false);
		assert(ctx.onus[0].offline_why == FTTR_OFFLINE_OTHER);
	}
	assert(laser_restarts == FTTR_MAX_RELOCKS && sl[0].regs > FTTR_MAX_RELOCKS);
	/* It works again: in service without another restart */
	sl[0].hung = false;
	run(120, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && !ctx.onus[0].omci_relocks);
	assert(laser_restarts == FTTR_MAX_RELOCKS);

	/* Not one burst counted since it registered: no reason either */
	hw_start(native, dba_mode);
	sl[1].here = sl[1].hung = sl[1].uncounted = true;
	for (int i = 0; i < 60 && !ctx.onus[0].online; i++)
		run(1, false);
	assert(ctx.onus[0].online);
	(void)offline_after(0, 60);
	assert(!ctx.onus[0].online && ctx.onus[0].offline_why == FTTR_OFFLINE_OTHER);
	assert(laser_restarts <= 1U);
	printf("hung slave, %s receiver, %s DBA: offline after %d s\n",
	       native ? "native" : "2x", dba_mode == FTTR_DBA_HW ? "hardware" : "static", t);
}

/*
 * Native receivers. The setup of the G7615V2 has drift control, the BIP watch
 * and the second try of a bad registration; the others have none of them.
 */
static void test_native_recovery(uint8_t set, uint8_t dba_mode, bool idle)
{
	const bool v2 = set == FTTR_NATIVE_G7615V2;
	unsigned int n;

	board(0xffffffffU, set, FTTR_URX_AUTO);
	hw_start(true, dba_mode);
	sl[0].idle = idle;
	assert(fttr_drift_mode(&ctx) == (v2 ? FTTR_DRIFT_ON : FTTR_DRIFT_OFF));
	ctx.cfg.drift_mode = FTTR_DRIFT_OFF;
	assert(fttr_drift_mode(&ctx) == FTTR_DRIFT_OFF);
	ctx.cfg.drift_mode = FTTR_DRIFT_AUTO;

	/* A lone slave in service with a few errors: left alone, not retuned */
	sl[0].here = true;
	run(120, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);
	sl[0].noisy = true;
	run(600, false);
	assert(sl[0].regs == 1U && !laser_restarts && !ctx.tune_mono);
	assert(!ctx.bip_watch_total == !v2);

	/* An error in every burst, but its OMCI still gets through: the laser
	 * restarts, not more often than the cap while that does not help
	 */
	sl[0].flood = true;
	run(20, false);
	assert(laser_restarts == v2);
	run(7200, false);
	assert(laser_restarts == (v2 ? FTTR_MAX_RELOCKS : 0U) && !ctx.tune_mono);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);

	/* It helps: one restart */
	hw_start(true, dba_mode);
	sl[0].idle = idle;
	sl[0].here = true;
	run(120, false);
	sl[0].bad = 1;
	sl[0].flood = true;
	run(20, false);
	assert(laser_restarts == v2);
	if (v2) {
		run(600, false);
		assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);
		assert(sl[0].regs == 2U && laser_restarts == 1U && !ctx.relocks);
	}

	/* It never gets well and its OMCI hardly gets through: it goes offline
	 * as silent and comes back by itself, which renews the budget. Alone
	 * the laser goes on restarting then, but a second slave gets into
	 * service and ends that.
	 */
	hw_start(true, dba_mode);
	sl[0].idle = idle;
	sl[0].bad = ~0U;
	sl[0].flood = true;
	sl[0].here = true;
	for (int i = 0; i < 12; i++) {
		n = laser_restarts;
		run(600, false);
		assert(laser_restarts - n <= 2U * FTTR_MAX_RELOCKS_BRINGUP);
	}
	assert(v2 ? laser_restarts > FTTR_MAX_RELOCKS : laser_restarts <= FTTR_MAX_RELOCKS);
	printf("never cured, native receiver, %s setup, %s DBA: %u laser restart(s) in 2 h\n",
	       zx201_native_profile(&ctx), ctx.dba_hw ? "hardware" : "static", laser_restarts);
	sl[1].here = true;
	assert(run(60, true));
	n = laser_restarts;
	run(3600, false);
	assert(laser_restarts == n && sl[1].regs == 1U);
	assert(ctx.onus[1].state == ONU_STATE_OMCI_SYNCED);

	/* Another slave is in service: the laser stays on, whatever the errors */
	hw_start(true, dba_mode);
	sl[0].idle = sl[1].idle = idle;
	sl[0].here = true;
	run(60, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);
	sl[1].bad = 1;
	sl[1].flood = true;
	sl[1].here = true;
	run(200, false);
	assert(!ctx.rereg_mono == !v2 && !laser_restarts);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && sl[0].regs == 1U);
	if (v2)
		assert(ctx.onus[1].state == ONU_STATE_OMCI_SYNCED && sl[1].regs == 2U);
	printf("recovery, native receiver, %s setup, %s DBA%s: %s\n", zx201_native_profile(&ctx),
	       ctx.dba_hw ? "hardware" : "static", idle ? ", OMCC bursts only" : "",
	       v2 ? "passed" : "off");
}

static void test_64_onus(void)
{
	struct fttr_dba_in in[FTTR_MAX_ONUS];
	struct fttr_dba_table t;
	uint64_t seen_alloc_omcc = 0, seen_alloc_data = 0;

	assert(FTTR_MAX_ONUS == 64 && FTTR_DBA_SLOTS == 128U);
	for (unsigned int i = 0; i < FTTR_MAX_ONUS; i++) {
		in[i].onu_id = (uint8_t)i;
		in[i].rate = FTTR_RATE_GPON;
		in[i].data = true;
	}
	fttr_dba_build(in, FTTR_MAX_ONUS, 0, 0, &t);
	assert(t.n == 128U && t.gap_head == 0 && t.new_head == 0x100U);
	for (unsigned int i = 0; i < t.n; i++) {
		unsigned int onu = t.e[i].alloc & 0xffU;

		assert(onu < 64U);
		if (t.e[i].alloc < 0x100U) {
			assert(t.e[i].slot == onu);
			seen_alloc_omcc |= 1ULL << onu;
		} else {
			assert(t.e[i].slot == 64U + onu);
			seen_alloc_data |= 1ULL << onu;
		}
	}
	assert(seen_alloc_omcc == ~0ULL && seen_alloc_data == ~0ULL);

	/* Static DBA with 64 service-open ONUs caps safely to 47 ONUs (94 entries) */
	memset(&ctx, 0, sizeof(ctx));
	ctx.hw_ready = true;
	ctx.laser_on = true;
	ctx.cfg.dba_mode = FTTR_DBA_STATIC;
	ctx.cfg.loid_mode = FTTR_LOID_LEGACY;
	for (unsigned int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &ctx.onus[i];

		o->present = o->online = true;
		o->onu_id = (uint8_t)i;
		o->omci_gem = (uint16_t)i;
		o->data_gem = (uint16_t)(0x100U + i);
		o->alloc_id = (uint16_t)(0x100U + i);
		o->auth_state = FTTR_AUTH_OPEN;
	}
	bwm_cap_n = 0;
	regs[ZX201_REG_DBA_BWMCMD] = 0x00f00000U;
	zx201_dba_static_map(&ctx);
	assert(bwm_cap_n == 47U * 2U);
	for (unsigned int i = 0; i < bwm_cap_n; i++) {
		uint16_t start = (uint16_t)(bwm_cap[i].lo >> 16);
		uint16_t stop = (uint16_t)(bwm_cap[i].lo & 0xffffU);

		assert(start <= stop && stop < 19440U);
	}
	assert((bwm_cap[bwm_cap_n - 1].hi & (ZX201_BWM_END_OF_FRM | ZX201_BWM_END_OF_MAP)) ==
	       (ZX201_BWM_END_OF_FRM | ZX201_BWM_END_OF_MAP));

	/* Static DBA prioritizes all 40 service-open ONUs over 24 unauthenticated ONUs */
	ctx.cfg.loid_mode = FTTR_LOID_ONLY;
	for (unsigned int i = 0; i < FTTR_MAX_ONUS; i++)
		ctx.onus[i].auth_state = i >= 24U ? FTTR_AUTH_OK : FTTR_AUTH_PENDING;
	bwm_cap_n = 0;
	regs[ZX201_REG_DBA_BWMCMD] = 0x00f00000U;
	zx201_dba_static_map(&ctx);
	/* 40 service-open (80 entries) + 7 unauthenticated (7 entries) = 87 entries */
	assert(bwm_cap_n == 87U);
	seen_alloc_data = 0;
	for (unsigned int i = 0; i < bwm_cap_n; i++) {
		uint16_t alloc = (uint16_t)((bwm_cap[i].hi >> 12) & 0xfffU);
		uint16_t start = (uint16_t)(bwm_cap[i].lo >> 16);
		uint16_t stop = (uint16_t)(bwm_cap[i].lo & 0xffffU);

		assert(start <= stop && stop < 19440U);
		if (alloc >= 0x100U)
			seen_alloc_data |= 1ULL << (alloc - 0x100U);
	}
	assert(seen_alloc_data == 0xffffffffff000000ULL);

	/* 32-bit hardware dying gasp register must not shift past 31 */
	memset(&ctx, 0, sizeof(ctx));
	ctx.hw_ready = true;
	ctx.laser_on = true;
	ctx.urx_ind_ok = true;
	ctx.urx_prof = FTTR_URX_STOCK;
	ctx.onus[0].present = ctx.onus[0].online = true;
	ctx.onus[0].onu_id = 0;
	ctx.onus[32].present = ctx.onus[32].online = true;
	ctx.onus[32].onu_id = 32;
	ctx.onus[63].present = ctx.onus[63].online = true;
	ctx.onus[63].onu_id = 63;
	regs[ZX201_REG_URX_GASP] = 0xffffffffU;
	now_us = 10000000LL;
	zx201_olt_los_tick(&ctx);
	assert(ctx.onus[0].gasp_mono == 10LL);
	assert(ctx.onus[32].gasp_mono == 0LL);
	assert(ctx.onus[63].gasp_mono == 0LL);

	/* Poll loop must drain queued OMCI replies for ONUs 50..63 before
	 * aging them out as silent for 30s.
	 */
	memset(&ctx, 0, sizeof(ctx));
	ctx.hw_ready = true;
	ctx.laser_on = true;
	ctx.urx_ind_ok = true;
	ctx.urx_prof = FTTR_URX_STOCK;
	ctx.dba_active = true;
	ctx.poll_tick = 1U;
	ctx.omci_sock = 0;
	now_us = 100000000LL;
	rxn = 0;
	for (unsigned int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &ctx.onus[i];

		o->present = o->online = true;
		o->onu_id = (uint8_t)i;
		o->omci_gem = (uint16_t)i;
		o->data_gem = (uint16_t)(0x100U + i);
		o->alloc_id = (uint16_t)(0x100U + i);
		o->state = ONU_STATE_OMCI_SYNCED;
		o->last_seen_mono = (i >= 50U) ? 69LL : 100LL;
		if (i >= 50U) {
			struct zx201_omci_frame f;

			memset(&f, 0, sizeof(f));
			f.tpid_be = htons(0x0701U);
			f.gem_be = htons((uint16_t)i);
			f.msg_type = 0x29U;
			f.dev_id = 0x0aU;
			f.me_class_be = htons(2U);
			f.trailer_len_be = htonl(0x00000028U);
			rxq[rxn++] = f;
		}
	}
	(void)zx201_olt_poll_ploam_and_ranging(&ctx);
	assert(rxn == 0U);
	for (unsigned int i = 50U; i < FTTR_MAX_ONUS; i++) {
		assert(ctx.onus[i].online);
		assert(ctx.onus[i].last_seen_mono >= 100LL);
	}
	printf("64 ONUs: hw DBA 128 slots, static cap 47 (service-open prioritized), gasp bounded, OMCI RX drained mid-poll\n");
}

int main(void)
{
	test_due();
	test_onu_stats();
	test_64_onus();
	test_cured(FTTR_LOID_LEGACY, false, 120);
	test_cured(FTTR_LOID_LEGACY, true, 120);
	test_cured(FTTR_LOID_ONLY, false, 180);
	test_cured(FTTR_LOID_ONLY, true, 180);
	test_cap();
	test_mute_me(12);
	test_mute_me(3000);
	test_loss_over();
	test_no_sync_count();
	test_auth_timeouts();
	test_poll_send_error();
	test_prov_send_error();
	test_config_send_error();
	test_auth_send_error();
	test_solo_omci_relock();
	test_solo_omci_relock_bounds();
	test_no_light(false, FTTR_DBA_HW);
	test_no_light(false, FTTR_DBA_STATIC);
	test_no_light(true, FTTR_DBA_STATIC);
	test_hung(false, FTTR_DBA_HW);
	test_hung(false, FTTR_DBA_STATIC);
	test_hung(true, FTTR_DBA_STATIC);
	test_receivers();
	/* The native receiver with the setup of the G7615V2 */
	board(0xffffffffU, FTTR_NATIVE_G7615V2, FTTR_URX_AUTO);
	test_no_light(true, FTTR_DBA_STATIC);
	test_hung(true, FTTR_DBA_STATIC);
	test_native_recovery(FTTR_NATIVE_G7615V2, FTTR_DBA_STATIC, false);
	test_native_recovery(FTTR_NATIVE_G7615V2, FTTR_DBA_HW, false);
	test_native_recovery(FTTR_NATIVE_G7615V2, FTTR_DBA_HW, true);
	test_native_recovery(FTTR_NATIVE_STOCK, FTTR_DBA_STATIC, false);
	test_native_recovery(FTTR_NATIVE_LEGACY, FTTR_DBA_STATIC, false);
	unlink(ZX201_DBA_SAVE);
	unlink(ZX201_DBA_GUARD);
	printf("test_rereg: all passed\n");
	return 0;
}
