/* regoggles_version.h — a service states which build it is.
 *
 * Every daemon calls regoggles_version_publish("<name>") at startup: it
 * writes /var/regoggles/version/<name> with "<version> <build> <commit>
 * <dirty> <exe> <pid>" (the pid makes the record live: sysd ignores one
 * left by an earlier start). The values come from build_info.h, which setup.sh
 * generates at every build from the product release; sysd's sys.versions
 * reads the files back and compares the running binaries with the image
 * and the opkg database, so a service replaced by an ipk / a hot deploy
 * is visible, not guessed. Header-only: the daemons share no library. */
#pragma once
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>
#include "build_info.h"

#ifndef REGOGGLES_VERSION
#define REGOGGLES_VERSION "dev"
#define REGOGGLES_BUILD   ""
#define REGOGGLES_COMMIT  ""
#define REGOGGLES_DIRTY   "1"
#endif

#define REGOGGLES_VERSION_DIR "/var/regoggles/version"

static inline __attribute__((unused)) void regoggles_version_publish(const char *name)
{
	char exe[256] = "";
	char path[160];
	ssize_t n;
	FILE *f;

	mkdir("/var/regoggles", 0755);
	mkdir(REGOGGLES_VERSION_DIR, 0755);
	n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (n > 0)
		exe[n] = '\0';
	snprintf(path, sizeof(path), "%s/%s", REGOGGLES_VERSION_DIR, name);
	f = fopen(path, "w");
	if (!f)
		return;
	fprintf(f, "%s %s %s %s %s %d\n", REGOGGLES_VERSION, REGOGGLES_BUILD,
		REGOGGLES_COMMIT, REGOGGLES_DIRTY, exe, getpid());
	fclose(f);
}
