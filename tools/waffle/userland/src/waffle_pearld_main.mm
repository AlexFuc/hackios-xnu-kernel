/*
 * waffle_pearld_main.mm - Clean-room standalone Face ID (Pearl) daemon entry
 * for OnePlus 12 (waffle, SM8650), installed at /annibale/bin/waffle_pearld.
 *
 * Replaces the stock /usr/libexec/biometrickitd + /usr/lib/libBKDM1.dylib
 * dlopen wrapper so the Face ID daemon runs as an ordinary AVFoundation camera
 * client (no com.apple.camera.iokit-user-access / nonstandard-client
 * entitlements, no init bindfs graft, 100% built from source in CI).
 *
 * Mirrors stock biometrickitd's bootstrap contract:
 *   1. Register XPC event stream handlers for notifyd and IOKit matching.
 *   2. Call BKDMInitialize() to publish com.apple.pearld and
 *      com.apple.biometrickitd Mach services via BiometricKitXPCServer.
 *   3. Post com.apple.BiometricKit.serverStarted and run the main runloop.
 */

#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <notify.h>
#include <os/log.h>
#include <signal.h>
#include <stdlib.h>

extern "C" {
int BKDMInitialize(void);
void BKDMTerminate(void);
}

typedef void (*wf_xpc_event_handler_t)(void *event);
typedef void (*wf_xpc_set_event_stream_handler_fn)(const char *stream,
    dispatch_queue_t targetq, void (^handler)(void *event));

static void
waffle_pearld_handle_term(int sig)
{
	(void)sig;
	BKDMTerminate();
	_exit(0);
}

int
main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	@autoreleasepool {
		os_log_t log = os_log_create("com.apple.BiometricKit", "Daemon-Pearl");
		if (log == nil) {
			log = OS_LOG_DEFAULT;
		}
		signal(SIGPIPE, SIG_IGN);
		signal(SIGTERM, waffle_pearld_handle_term);

		wf_xpc_set_event_stream_handler_fn set_stream =
		    (wf_xpc_set_event_stream_handler_fn)dlsym(RTLD_DEFAULT,
		        "xpc_set_event_stream_handler");
		if (set_stream != NULL) {
			set_stream("com.apple.notifyd.matching",
			    dispatch_get_main_queue(), ^(void *event) {
				(void)event;
			});
			set_stream("com.apple.iokit.matching",
			    dispatch_get_main_queue(), ^(void *event) {
				(void)event;
			});
		}

		int rc = BKDMInitialize();
		if (rc == ENODEV) {
			os_log_info(log, "waffle_pearld: /dev/annibale-face absent, exiting cleanly");
			return 0;
		}
		if (rc != 0) {
			os_log_error(log, "waffle_pearld: BKDMInitialize failed rc=%d", rc);
			return 1;
		}

		(void)notify_post("com.apple.BiometricKit.serverStarted");
		[[NSRunLoop currentRunLoop] run];
		BKDMTerminate();
	}
	return 0;
}
