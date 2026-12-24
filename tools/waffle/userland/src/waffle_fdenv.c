/*
 * fd_debug=FLAGS (boot-arg): freedreno's FD_MESA_DEBUG for the processes libannibale-sbmetal-experiment.dylib is
 * injected into (SpringBoard, backboardd, iconservicesagent, MercuryPosterExtension: etc/inject.conf), set
 * before anything there creates a Metal device -- freedreno reads it once, when its screen is made. FLAGS is
 * freedreno's own comma-separated list (sysmem, gmem, noubwc, nolrz, ...); a variable already in the
 * environment is left as it is. Nothing happens without the boot-arg.
 *
 * Built first into the dylib (waffle-input26.yml), so this constructor runs before the others in it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <CoreFoundation/CoreFoundation.h>

__attribute__((constructor)) static void
wf_disable_surface_compression(void)
{
	CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), kCFBooleanFalse,
	    kCFPreferencesCurrentApplication);
	CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), kCFBooleanFalse,
	    kCFPreferencesAnyApplication);
	(void)CFPreferencesSynchronize(kCFPreferencesCurrentApplication,
	    kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
	(void)CFPreferencesSynchronize(kCFPreferencesAnyApplication,
	    kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
}

__attribute__((constructor)) static void
wf_fdenv(void)
{
	char args[2048] = "", flags[128], line[256];
	size_t size = sizeof(args) - 1, n = 0;
	const char *at;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return;
	}
	for (at = strstr(args, "fd_debug="); at != NULL && at != args && at[-1] != ' '; at = strstr(at + 1, "fd_debug=")) {
	}
	if (at == NULL) {
		return;
	}
	at += strlen("fd_debug=");
	while (at[n] != '\0' && at[n] != ' ' && n < sizeof(flags) - 1) {
		flags[n] = at[n];
		n++;
	}
	flags[n] = '\0';
	if (n == 0) {
		return;
	}
	setenv("FD_MESA_DEBUG", flags, 0);
	snprintf(line, sizeof(line), "waffle_fdenv: %s[%d]: FD_MESA_DEBUG=%s\n", getprogname(), getpid(),
	    getenv("FD_MESA_DEBUG"));
	sysctlbyname("kern.annibale.say", NULL, NULL, line, strlen(line) + 1);
}
