/*
 * annibale_qtee.h - SM8750 QTEE ShmBridge, SMCInvoke transport, QSEE listeners
 * (RPMB 0x2000, FS 0x0a, TIME 0x0b), and CPFM (qwes TA, UID 119) client.
 */

#ifndef _ANNIBALE_QTEE_H_
#define _ANNIBALE_QTEE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Initialize QTEE ShmBridge, listeners, embedded qwes TA, and CPFM handle. */
int annibale_qtee_init(void);

/* Returns true once CPFM handle is open and ready to service requests. */
bool annibale_qtee_ready(void);

/*
 * Invoke CPFM CheckSecured (is_secure=true, op=4) or CheckFeatureIds
 * (is_secure=false, op=7) with QTEE busy retry semantics.
 * Returns 0 on QTEE OBJECT_OK, positive QTEE error code, or negative errno.
 */
int annibale_qtee_pfm_check(bool is_secure, const uint8_t *req, size_t req_len,
    uint8_t *resp_out, size_t resp_cap, size_t *resp_len_out);

#endif /* _ANNIBALE_QTEE_H_ */
