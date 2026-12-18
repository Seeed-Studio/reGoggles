/*
 * regoggles-bootguard — arm the hardware watchdog at the start of rcS and
 * disarm it once otad confirms the boot (/tmp/boot-confirmed). If boot hangs
 * (e.g. an init loop or a dead gateway) past the deadline, stop feeding so
 * the SoC watchdog resets into U-Boot's bootcount -> rollback -> FEL chain.
 */

#include <errno.h>
#include <fcntl.h>
#include <linux/watchdog.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>

#define LOCK_PATH       "/tmp/bootguard.lock"
#define CONFIRMED_PATH  "/tmp/boot-confirmed"
#define WDT_DEV         "/dev/watchdog"
#define WDT_TIMEOUT_S   16
#define DEFAULT_DEADLINE_S 180

static void klog(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	int n = snprintf(buf, sizeof(buf), "<5>regoggles-bootguard: ");
	va_start(ap, fmt);
	n += vsnprintf(buf + n, sizeof(buf) - (size_t)n, fmt, ap);
	va_end(ap);
	if (n >= (int)sizeof(buf))
		n = (int)sizeof(buf) - 1;
	if (n == 0 || buf[n - 1] != '\n') {
		if (n < (int)sizeof(buf) - 1)
			buf[n++] = '\n';
		else
			buf[sizeof(buf) - 1] = '\n';
	}
	int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		ssize_t _r = write(fd, buf, (size_t)n);
		(void)_r;
		close(fd);
	}
}

static long mono_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long)ts.tv_sec;
}

static void protect_oom(void)
{
	int fd = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		ssize_t _r = write(fd, "-1000\n", 6);
		(void)_r;
		close(fd);
	}
}

int main(int argc, char **argv)
{
	int deadline = DEFAULT_DEADLINE_S;
	if (argc >= 2) {
		int v = atoi(argv[1]);
		if (v >= 20 && v <= 600)
			deadline = v;
	}

	signal(SIGHUP, SIG_IGN);

	if (access(CONFIRMED_PATH, F_OK) == 0)
		return 0;

	int lfd = open(LOCK_PATH, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	if (lfd < 0 || flock(lfd, LOCK_EX | LOCK_NB) < 0)
		return 0;

	protect_oom();

	int wfd = open(WDT_DEV, O_WRONLY | O_CLOEXEC);
	int wdt_to = WDT_TIMEOUT_S;
	if (wfd >= 0) {
		if (ioctl(wfd, WDIOC_SETTIMEOUT, &wdt_to) < 0)
			wdt_to = WDT_TIMEOUT_S;
		ioctl(wfd, WDIOC_KEEPALIVE, 0);
		klog("armed (%ds hardware watchdog, %ds boot deadline)", wdt_to, deadline);
	} else {
		klog("open %s failed (%s), falling back to software reboot on timeout",
		     WDT_DEV, strerror(errno));
	}

	int kick = wdt_to / 4;
	if (kick < 2)
		kick = 2;
	if (kick > 4)
		kick = 4;

	long start = mono_s();
	for (;;) {
		if (access(CONFIRMED_PATH, F_OK) == 0) {
			if (wfd >= 0) {
				ssize_t _r = write(wfd, "V", 1);
				(void)_r;
				close(wfd);
			}
			klog("boot confirmed (%lds), watchdog disarmed", mono_s() - start);
			return 0;
		}
		long elapsed = mono_s() - start;
		if (elapsed >= deadline) {
			klog("boot not confirmed after %lds — triggering reset", elapsed);
			{
				FILE *cf = fopen("/mnt/UDISK/regoggles-crash.log", "a");
				if (cf) {
					fprintf(cf, "=== up %lds bootguard: boot not confirmed, triggering reset ===\n", elapsed);
					fclose(cf);
					sync();
				}
			}
			if (wfd >= 0) {
				/* stop feeding; hardware WDT resets the SoC within wdt_to s */
				sleep((unsigned)(wdt_to + 15));
			}
			sync();
			reboot(RB_AUTOBOOT);
			return 1;
		}
		if (wfd >= 0)
			ioctl(wfd, WDIOC_KEEPALIVE, 0);
		sleep((unsigned)kick);
	}
}
