// Host-test shims for waffle_faced (linked only by test-waffle-faced-vision.py).
//
// The daemon talks to the kernel gate /dev/annibale-face and to SpringBoard via
// Darwin notifications.  A macOS test build compiles waffle_faced.mm with
// -DWAFFLE_FACED_HOST_TEST, which redirects those five calls here.  Every call
// is appended as one text line to the file named by WAFFLE_FACED_HOST_EVENTS so
// the Python test can assert on the exact MATCH request fields and on whether
// a notification was posted.
#import <Foundation/Foundation.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "waffle_faced_compat.h"

static FILE *
wf_ht_open(const char *mode)
{
	const char *p = getenv("WAFFLE_FACED_HOST_EVENTS");
	if (p == NULL || p[0] == '\0') {
		return NULL;
	}
	return fopen(p, mode);
}

static void
wf_ht_append(NSString *line)
{
	FILE *f = wf_ht_open("a");
	if (f != NULL) {
		fputs(line.UTF8String, f);
		fputs("\n", f);
		fclose(f);
	}
}

static unsigned
wf_ht_count(const char *prefix)
{
	FILE *f = wf_ht_open("r");
	if (f == NULL) {
		return 0u;
	}
	char buf[256];
	unsigned n = 0u;
	size_t plen = strlen(prefix);
	while (fgets(buf, sizeof(buf), f) != NULL) {
		if (strncmp(buf, prefix, plen) == 0) {
			n++;
		}
	}
	fclose(f);
	return n;
}

extern "C" int
wf_hosttest_face_status(struct wfface_status *st)
{
	if (st == NULL) {
		return -1;
	}
	memset(st, 0, sizeof(*st));
	st->version = WFFACE_ABI_VERSION;
	st->registered = 1u;
	st->match_ok_count = wf_ht_count("match ");
	st->match_reject_count = wf_ht_count("reject ");
	st->bio_unlock_armed_count = wf_ht_count("armed ");
	st->acm_granted_count = 0u;
	st->last_errno = 0;
	return 0;
}

extern "C" int
wf_hosttest_face_match(uint32_t uid, bool for_unlock, struct wfface_match_req *out)
{
	struct wfface_match_req req;
	memset(&req, 0, sizeof(req));
	req.uid = uid;
	req.for_unlock = for_unlock ? 1u : 0u;
	req.for_credential_set = 0u;
	req.acm_context_len = 0u;
	if (!(uid == WFFACE_ANY_UID || (uid >= 501u && uid < 10000u)) || !for_unlock) {
		req.result = EINVAL;
		wf_ht_append(@"reject invalid-request");
		if (out != NULL) {
			*out = req;
		}
		errno = EINVAL;
		return -1;
	}
	const char *arm = getenv("WAFFLE_FACED_HOST_ARM");
	bool armed = !(arm != NULL && strcmp(arm, "0") == 0);
	req.bio_unlock_armed = armed ? 1u : 0u;
	req.result = 0;
	wf_ht_append([NSString stringWithFormat:@"match uid=%u unlock=%u cred=%u armed=%u",
	    uid, req.for_unlock, req.for_credential_set, req.bio_unlock_armed]);
	if (armed) {
		wf_ht_append([NSString stringWithFormat:@"armed uid=%u", uid]);
	}
	if (out != NULL) {
		*out = req;
	}
	return 0;
}

extern "C" int
wf_hosttest_face_drop(void)
{
	wf_ht_append(@"drop");
	return 0;
}

extern "C" int
wf_hosttest_notify(const char *name)
{
	wf_ht_append([NSString stringWithFormat:@"notify %s", name ?: ""]);
	return 0;
}
