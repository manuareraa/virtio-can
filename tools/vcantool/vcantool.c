/* SPDX-License-Identifier: Apache-2.0
 *
 * vcantool: small SocketCAN test tool that builds on QNX 8 (qnx/socketcan,
 * hw/socketcan.h) and Linux (linux/can.h). Used for the virtio-can demo and
 * metrics. Written for this project; no code copied from other CAN tools.
 *
 *   vcantool IF send ID#HEX [-n N]         send frames (ID 3 hex digits = SFF, 8 = EFF; ## = CAN FD)
 *   vcantool IF dump [-n N] [-t S] [-e M]  print received frames (-t: exit after S idle seconds;
 *                                          -e: also receive error frames of classes M, CAN_RAW_ERR_FILTER)
 *   vcantool IF echo [-n N] [-i ID] [-t S] reply to frames with id ID (default 123) with id+1, same payload
 *   vcantool IF ping [-n N] [-i ID] [--fd] round trip via a peer running echo; prints p50/p99/max
 *   vcantool IF flood [-n N] [-i ID] [-r FPS] [--fd] send N frames carrying a 64-bit sequence number
 *   vcantool IF check [-n N] [-i ID] [-t S] receive and verify the sequence: loss, reorder, duplicates, fps
 */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <net/if.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __QNX__
#include <hw/socketcan.h>
#else
#include <linux/can.h>
#include <linux/can/raw.h>
#endif

static int  g_fd_mode;
static long g_count = 1;
static int  g_count_set;
static uint32_t g_id = 0x123;
static int  g_timeout_s = 10;
static int  g_timeout_set;
static long g_rate;            /* flood pacing, frames/s; 0 = as fast as possible */
static uint32_t g_err_mask;    /* dump -e: CAN_ERR_* classes to receive; 0 = none */

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int open_can(const char *ifname)
{
	struct sockaddr_can addr;
	struct ifreq ifr;
	int on = 1, s = socket(PF_CAN, SOCK_RAW, CAN_RAW);

	if (s < 0) { perror("socket(PF_CAN)"); exit(1); }
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
	if (ioctl(s, SIOCGIFINDEX, &ifr) < 0) { perror("SIOCGIFINDEX"); exit(1); }
	memset(&addr, 0, sizeof(addr));
#ifdef __QNX__
	addr.sa_len = sizeof(addr);
	addr.can_ifindex = ifr.ifr_ifru.ifru_index;
#else
	addr.can_ifindex = ifr.ifr_ifindex;
#endif
	addr.can_family = AF_CAN;
	if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) { perror("bind"); exit(1); }
	if (setsockopt(s, SOL_CAN_RAW, CAN_RAW_FD_FRAMES, &on, sizeof(on)) < 0 && g_fd_mode) {
		perror("setsockopt(CAN_RAW_FD_FRAMES)");
		exit(1);
	}
	if (g_err_mask != 0 &&
	    setsockopt(s, SOL_CAN_RAW, CAN_RAW_ERR_FILTER, &g_err_mask, sizeof(g_err_mask)) < 0) {
		perror("setsockopt(CAN_RAW_ERR_FILTER)");
		exit(1);
	}
	return s;
}

/* Frames are handled as canfd_frame; classic frames use the first CAN_MTU bytes. */
static ssize_t rx(int s, struct canfd_frame *f, int timeout_ms)
{
	struct pollfd p = { .fd = s, .events = POLLIN };
	int r = poll(&p, 1, timeout_ms);

	if (r <= 0)
		return r;               /* 0 = timeout */
	return read(s, f, sizeof(*f));
}

static int tx(int s, const struct canfd_frame *f, bool fd)
{
	size_t n = fd ? CANFD_MTU : CAN_MTU;
	int retries = 0;

	for (;;) {
		ssize_t w = write(s, f, n);
		if (w == (ssize_t)n)
			return retries;
		if (w < 0 && (errno == ENOBUFS || errno == EAGAIN) && retries < 100000) {
			retries++;
			struct timespec d = { 0, 20000 };
			nanosleep(&d, NULL);
			continue;
		}
		perror("write");
		exit(1);
	}
}

static void print_frame(const struct canfd_frame *f, ssize_t n)
{
	bool fd = n == (ssize_t)CANFD_MTU;
	uint32_t id = f->can_id;

	if (id & CAN_ERR_FLAG)
		printf("ERROR  %08" PRIx32 " ", id & CAN_ERR_MASK);
	else if (id & CAN_EFF_FLAG)
		printf("%08" PRIX32 " ", id & CAN_EFF_MASK);
	else
		printf("     %03" PRIX32 " ", id & CAN_SFF_MASK);
	printf("%s[%02u] ", fd ? "FD" : (id & CAN_RTR_FLAG) ? "RTR" : "  ", f->len);
	if (!(id & CAN_RTR_FLAG))
		for (int i = 0; i < f->len; i++)
			printf(" %02X", f->data[i]);
	printf("\n");
}

static int parse_frame(const char *arg, struct canfd_frame *f, bool *fd)
{
	const char *h = strchr(arg, '#');
	size_t idlen;

	if (!h) return -1;
	memset(f, 0, sizeof(*f));
	idlen = (size_t)(h - arg);
	f->can_id = (uint32_t)strtoul(arg, NULL, 16);
	if (idlen == 8) f->can_id |= CAN_EFF_FLAG;
	h++;
	*fd = false;
	if (*h == '#') { *fd = true; h++; f->flags = 0; }
	if (*h == 'R') { f->can_id |= CAN_RTR_FLAG; return 0; }
	while (h[0] && h[1] && f->len < (*fd ? 64 : 8)) {
		unsigned v;
		if (h[0] == '.') { h++; continue; }
		if (sscanf(h, "%2x", &v) != 1) return -1;
		f->data[f->len++] = (uint8_t)v;
		h += 2;
	}
	return 0;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

static void put_seq(struct canfd_frame *f, uint64_t seq, bool fd)
{
	f->len = fd ? 64 : 8;
	for (int i = 0; i < 8; i++)
		f->data[i] = (uint8_t)(seq >> (8 * i));
	for (int i = 8; i < f->len; i++)
		f->data[i] = (uint8_t)(seq + (uint64_t)i);
}

static uint64_t get_seq(const struct canfd_frame *f)
{
	uint64_t s = 0;
	for (int i = 0; i < 8; i++)
		s |= (uint64_t)f->data[i] << (8 * i);
	return s;
}

static int cmd_ping(int s)
{
	uint64_t *rtt = calloc((size_t)g_count, sizeof(uint64_t));
	long ok = 0, lost = 0, bad = 0;
	struct canfd_frame f, r;

	for (long i = 0; i < g_count; i++) {
		memset(&f, 0, sizeof(f));
		f.can_id = g_id;
		put_seq(&f, (uint64_t)i, g_fd_mode);
		uint64_t t0 = now_ns();
		tx(s, &f, g_fd_mode);
		for (;;) {
			ssize_t n = rx(s, &r, 1000);
			if (n <= 0) { lost++; break; }
			if ((r.can_id & CAN_EFF_MASK) != ((g_id + 1) & CAN_EFF_MASK))
				continue;       /* not our echo */
			if (get_seq(&r) != (uint64_t)i ||
			    memcmp(r.data, f.data, f.len) != 0) { bad++; continue; }
			rtt[ok++] = now_ns() - t0;
			break;
		}
	}
	qsort(rtt, (size_t)ok, sizeof(uint64_t), cmp_u64);
	if (ok == 0) { printf("ping: no replies (lost %ld)\n", lost); return 1; }
	printf("ping: sent %ld ok %ld lost %ld mismatched %ld %s\n", g_count, ok, lost, bad,
	    g_fd_mode ? "fd64" : "classic8");
	printf("rtt_us min %.1f p50 %.1f p90 %.1f p99 %.1f p999 %.1f max %.1f\n",
	    rtt[0] / 1e3, rtt[ok / 2] / 1e3, rtt[ok * 90 / 100] / 1e3, rtt[ok * 99 / 100] / 1e3,
	    rtt[ok * 999 / 1000] / 1e3, rtt[ok - 1] / 1e3);
	free(rtt);
	return lost || bad;
}

static int cmd_flood(int s)
{
	struct canfd_frame f;
	long retries = 0;
	uint64_t t0 = now_ns();

	for (long i = 0; i < g_count; i++) {
		memset(&f, 0, sizeof(f));
		f.can_id = g_id;
		put_seq(&f, (uint64_t)i, g_fd_mode);
		if (g_rate > 0) {
			uint64_t due = t0 + (uint64_t)i * 1000000000ull / (uint64_t)g_rate;
			while (now_ns() < due)
				;
		}
		retries += tx(s, &f, g_fd_mode);
	}
	double sec = (now_ns() - t0) / 1e9;
	printf("flood: sent %ld %s frames in %.3f s = %.0f frames/s (target %ld, 0 = unpaced; ENOBUFS retries %ld)\n",
	    g_count, g_fd_mode ? "fd64" : "classic8", sec, g_count / sec, g_rate, retries);
	return 0;
}

static int cmd_check(int s)
{
	struct canfd_frame r;
	long got = 0, reorder = 0, dup = 0, corrupt = 0, other = 0;
	uint64_t next_max = 0, t_first = 0, t_last = 0;
	uint8_t *seen = calloc((size_t)g_count, 1);
	int rcvbuf;
	socklen_t optlen = sizeof(rcvbuf);

	/* Big receive buffer so a slow reader does not count as bus loss. The
	 * stack caps it (QNX: kern.ipc.maxsockbuf), so step down until accepted. */
	for (rcvbuf = 16 * 1024 * 1024; rcvbuf >= 64 * 1024; rcvbuf /= 2)
		if (setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf)) == 0)
			break;
	if (getsockopt(s, SOL_SOCKET, SO_RCVBUF, &rcvbuf, &optlen) != 0)
		rcvbuf = -1;

	fprintf(stderr, "check: waiting for %ld frames with id 0x%" PRIx32 " (SO_RCVBUF %d)\n",
	    g_count, g_id, rcvbuf);
	while (got < g_count) {
		ssize_t n = rx(s, &r, got ? g_timeout_s * 1000 : 600000);
		if (n <= 0) break;
		if ((r.can_id & CAN_EFF_MASK) != (g_id & CAN_EFF_MASK)) { other++; continue; }
		uint64_t q = get_seq(&r);
		struct canfd_frame want;
		memset(&want, 0, sizeof(want));
		put_seq(&want, q, r.len == 64);
		if ((r.len != 8 && r.len != 64) || memcmp(r.data, want.data, r.len) != 0 ||
		    q >= (uint64_t)g_count) { corrupt++; continue; }
		if (!t_first) t_first = now_ns();
		t_last = now_ns();
		if (seen[q]) { dup++; continue; }
		seen[q] = 1;
		/* Reordered = arrived after a frame with a higher sequence number.
		 * A gap alone is loss, not reordering. */
		if (q + 1 < next_max) reorder++;
		if (q + 1 > next_max) next_max = q + 1;
		got++;
	}
	long lost = g_count - got;
	double sec = (t_last - t_first) / 1e9;
	printf("check: expected %ld received %ld lost %ld reordered %ld duplicates %ld corrupt %ld other_ids %ld\n",
	    g_count, got, lost, reorder, dup, corrupt, other);
	if (got > 1)
		printf("check: %.3f s first-to-last = %.0f frames/s\n", sec, (got - 1) / sec);
	free(seen);
	return (lost || reorder || dup || corrupt) ? 1 : 0;
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: vcantool IF send|dump|echo|ping|flood|check [ID#HEX] [-n N] [-i ID] [-t S] [-r FPS] [-e ERRMASK] [--fd]\n");
		return 2;
	}
	const char *ifname = argv[1], *cmd = argv[2], *frame = NULL;
	for (int i = 3; i < argc; i++) {
		if (!strcmp(argv[i], "-n") && i + 1 < argc) { g_count = atol(argv[++i]); g_count_set = 1; }
		else if (!strcmp(argv[i], "-i") && i + 1 < argc) g_id = (uint32_t)strtoul(argv[++i], NULL, 16);
		else if (!strcmp(argv[i], "-t") && i + 1 < argc) { g_timeout_s = atoi(argv[++i]); g_timeout_set = 1; }
		else if (!strcmp(argv[i], "-r") && i + 1 < argc) g_rate = atol(argv[++i]);
		else if (!strcmp(argv[i], "-e") && i + 1 < argc) g_err_mask = (uint32_t)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--fd")) g_fd_mode = 1;
		else frame = argv[i];
	}
	if (frame && strstr(frame, "##")) g_fd_mode = 1;
	int s = open_can(ifname);
	setvbuf(stdout, NULL, _IOLBF, 0);

	if (!strcmp(cmd, "send")) {
		struct canfd_frame f; bool fd;
		if (!frame || parse_frame(frame, &f, &fd)) { fprintf(stderr, "bad frame\n"); return 2; }
		for (long i = 0; i < g_count; i++) tx(s, &f, fd);
		return 0;
	}
	if (!strcmp(cmd, "dump") || !strcmp(cmd, "echo")) {
		bool echo = cmd[0] == 'e';
		struct canfd_frame f;
		for (long i = 0; !g_count_set || i < g_count; i++) {
			ssize_t n = rx(s, &f, g_timeout_set ? g_timeout_s * 1000 : -1);
			if (n == 0) return 0;           /* idle timeout */
			if (n < 0) { perror("read"); return 1; }
			if (echo) {
				/* Answer only the ping id: two echoers on one bus would
				 * otherwise bounce each other's replies forever. */
				if (f.can_id & (CAN_ERR_FLAG | CAN_RTR_FLAG)) continue;
				if ((f.can_id & CAN_EFF_MASK) != (g_id & CAN_EFF_MASK)) continue;
				f.can_id = (f.can_id & CAN_EFF_FLAG) | (((f.can_id & CAN_EFF_MASK) + 1) &
				    ((f.can_id & CAN_EFF_FLAG) ? CAN_EFF_MASK : CAN_SFF_MASK));
				tx(s, &f, n == (ssize_t)CANFD_MTU);
			} else {
				print_frame(&f, n);
			}
		}
		return 0;
	}
	if (!strcmp(cmd, "ping"))  return cmd_ping(s);
	if (!strcmp(cmd, "flood")) return cmd_flood(s);
	if (!strcmp(cmd, "check")) return cmd_check(s);
	fprintf(stderr, "unknown command %s\n", cmd);
	return 2;
}
