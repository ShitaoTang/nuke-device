// SPDX-License-Identifier: GPL-2.0
/*
 * Nuclear Launch Console — userspace test for /dev/nuke0
 *
 * Usage:
 *   gcc -o test_nuke test_nuke.c
 *   ./test_nuke [countdown_seconds]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <errno.h>

/* Must match drivers/nuke/nuke.c */
#define NUKE_IOCTL_MAGIC      'N'
#define NUKE_ARM               _IO(NUKE_IOCTL_MAGIC, 1)
#define NUKE_LAUNCH            _IO(NUKE_IOCTL_MAGIC, 2)
#define NUKE_ABORT             _IO(NUKE_IOCTL_MAGIC, 3)
#define NUKE_SET_COUNTDOWN    _IOW(NUKE_IOCTL_MAGIC, 4, unsigned int)
#define NUKE_GET_STATUS       _IOR(NUKE_IOCTL_MAGIC, 5, unsigned int)

#define NUKE_STATUS_ARMED      (1 << 0)
#define NUKE_STATUS_COUNTING   (1 << 1)
#define NUKE_STATUS_DONE       (1 << 2)
#define NUKE_STATUS_ABORTED    (1 << 3)

static const char *status_str(unsigned int s)
{
	if (s & NUKE_STATUS_DONE)     return "IMPACT CONFIRMED";
	if (s & NUKE_STATUS_ABORTED)  return "ABORTED";
	if (s & NUKE_STATUS_COUNTING) return "IN FLIGHT";
	if (s & NUKE_STATUS_ARMED)    return "ARMED";
	return "IDLE";
}

static void compute_expected(const char *payload, size_t len, unsigned int *result)
{
	unsigned int xsum = 0;
	*result = 0;
	for (size_t i = 0; i < len; i++) {
		xsum ^= (unsigned int)(unsigned char)payload[i] << ((i & 3) * 8);
		if ((i & 3) == 3 || i == len - 1) {
			*result ^= xsum;
			xsum = 0;
		}
	}
}

int main(int argc, char *argv[])
{
	const char *payload =
		"TARGET: 34.384497N 132.453164E  YIELD: 100MT  AUTH: 0xDEFCON1";
	int countdown = (argc > 1) ? atoi(argv[1]) : 3;
	unsigned int result, expected, status;
	int fd, ret;

	fd = open("/dev/nuke0", O_RDWR);
	if (fd < 0) {
		perror("open /dev/nuke0");
		fprintf(stderr, "Is the nuke module loaded?\n");
		return 1;
	}

	/* ---- Show initial status ---- */
	ret = ioctl(fd, NUKE_GET_STATUS, &status);
	if (ret < 0) {
		perror("ioctl NUKE_GET_STATUS");
		close(fd);
		return 1;
	}
	printf("[STATUS] %s (0x%08x)\n", status_str(status), status);

	/* ---- Load payload ---- */
	size_t payload_len = strlen(payload);
	ssize_t written = write(fd, payload, payload_len);
	if (written < 0) {
		perror("write payload");
		close(fd);
		return 1;
	}
	printf("[PAYLOAD] wrote %zd bytes: \"%s\"\n", written, payload);

	/* ---- Pre-compute expected result ---- */
	compute_expected(payload, payload_len, &expected);
	printf("[EXPECT] XOR checksum = 0x%08x\n", expected);

	/* ---- ARM ---- */
	printf("[ARM] arming device...\n");
	ret = ioctl(fd, NUKE_ARM);
	if (ret < 0) {
		perror("ioctl NUKE_ARM");
		close(fd);
		return 1;
	}

	ret = ioctl(fd, NUKE_GET_STATUS, &status);
	printf("[STATUS] %s (0x%08x)\n", status_str(status), status);

	/* ---- Set countdown ---- */
	printf("[COUNTDOWN] setting to %d seconds\n", countdown);
	ret = ioctl(fd, NUKE_SET_COUNTDOWN, (unsigned int)countdown);
	if (ret < 0) {
		perror("ioctl NUKE_SET_COUNTDOWN");
		close(fd);
		return 1;
	}

	/* ---- LAUNCH ---- */
	printf("\n"
	       "    ╔══════════════════════════════════════╗\n"
	       "    ║    *** NUCLEAR LAUNCH INITIATED ***  ║\n"
	       "    ╚══════════════════════════════════════╝\n\n");
	printf("[LAUNCH] missile away — countdown started\n");
	ret = ioctl(fd, NUKE_LAUNCH);
	if (ret < 0) {
		perror("ioctl NUKE_LAUNCH");
		close(fd);
		return 1;
	}

	/* ---- Poll status during countdown ---- */
	while (1) {
		sleep(1);
		ret = ioctl(fd, NUKE_GET_STATUS, &status);
		if (ret < 0) {
			perror("ioctl NUKE_GET_STATUS");
			break;
		}
		if (status & NUKE_STATUS_DONE || status & NUKE_STATUS_ABORTED)
			break;
		printf("[COUNTING] %s\n", status_str(status));
	}

	/* ---- Read result (blocks until ISR delivers) ---- */
	printf("[WAIT] waiting for impact report...\n");
	ret = read(fd, &result, sizeof(result));
	if (ret < 0) {
		perror("read result");
		close(fd);
		return 1;
	}
	if (ret == 0) {
		printf("[RESULT] LAUNCH ABORTED — no damage assessment\n");
	} else {
		printf("\n"
		       "    ╔══════════════════════════════════════╗\n"
		       "    ║     *** IMPACT CONFIRMED ***         ║\n"
		       "    ╚══════════════════════════════════════╝\n"
		       "\n"
		       "    Damage assessment: 0x%08x", result);
		if (result == expected)
			printf(" (MATCH — payload integrity verified)\n\n");
		else
			printf(" (MISMATCH — expected 0x%08x)\n\n", expected);
	}

	close(fd);
	printf("Console deactivated.\n");
	return (result == expected) ? 0 : 1;
}
