#!/usr/bin/env python3
"""Host tests for the OnePlus 12 (waffle) Face ID BKDM plugin (libBKDM1.dylib).

Covers:
  - pure-C policy/wire/identity-blob helpers from waffle_bkdm_policy.h
    compiled on the host (C11 and C++17, ASan+UBSan)
  - static contracts tying waffle_bkdm_pearl.mm -> build_waffle_bkdm.sh ->
    waffle_root.py (init/libBKDM1/pearl LaunchDaemon) -> annibale_face kernel
    trust path -> CI workflow
"""
from pathlib import Path
import importlib.util
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "tools/waffle/userland/src"
POLICY_H = SRC / "waffle_bkdm_policy.h"
TAP_H = SRC / "waffle_face_tap.h"
PRIVATE_H = SRC / "waffle_bkdm_private.h"
PLUGIN = SRC / "waffle_bkdm_pearl.mm"
CORE_H = SRC / "waffle_face_core.h"
CORE_MM = SRC / "waffle_face_core.mm"
BUILD_SH = ROOT / "tools/waffle/build_waffle_bkdm.sh"
WAFFLE_ROOT = ROOT / "tools/waffle/waffle_root.py"
INIT_PATCH = ROOT / "tools/waffle/userland/pearl-bkdm.patch"
TAP_PATCH = ROOT / "tools/waffle/userland/phase3-face-tap.patch"
FACE_H = ROOT / "xnu/files/bsd/sys/annibale_face.h"
FACE_C = ROOT / "xnu/files/bsd/dev/annibale/annibale_face.c"
CAM_H = ROOT / "xnu/files/bsd/sys/annibale_camera.h"
CI_YML = ROOT / ".github/workflows/waffle-input26.yml"

C_HARNESS = r"""
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "waffle_bkdm_policy.h"
#include "waffle_face_tap.h"
#include "waffle_face_embed.h"
#include "annibale_camera.h"

static void check_structs(void)
{
    assert(sizeof(struct wpearl_ident) == 20u);
    assert(sizeof(struct wpearl_record) == 40u);
    assert(sizeof(struct wpearl_last_match) == 32u);
    assert(sizeof(struct wpearl_daemon_info) == 23u);
    assert(sizeof(struct wpearl_catacomb_state) == 8u);
    assert(sizeof(struct wpearl_ident) == 20u);
    assert(sizeof(struct wpearl_presence_state) == 42u);
    assert(sizeof(struct wpearl_enroll_node_info) == 59u);
    assert(offsetof(struct wpearl_enroll_node_info, ps) == 4u);
    assert(offsetof(struct wpearl_enroll_node_info, rows) == 46u);
    assert(offsetof(struct wpearl_enroll_node_info, cols) == 48u);
    assert(offsetof(struct wpearl_enroll_node_info, poses) == 50u);
    assert(offsetof(struct wpearl_presence_state, pitch) == 13u);
    assert(offsetof(struct wpearl_presence_state, yaw) == 17u);
    assert(offsetof(struct wpearl_presence_state, roll) == 21u);
    assert(WPEARL_IDENTITY_TYPE_FACE == 4);
    assert(WPEARL_ENROLL_COMPLETE_SETTLE_MS >= 600u);
    assert(WPEARL_ENROLL_SCAN2_SAMPLES >= 2u);
    assert(WPEARL_MAX_IDENTITIES == 1u);
    assert(WPEARL_ACCOUNT_UID == 501u);
    assert(wpearl_catalog_flags_on_clear(WPEARL_CATALOG_LOADED) == 0u);
    assert(wpearl_catalog_flags_on_clear(WPEARL_CATALOG_LOADED | WPEARL_CATALOG_DIRTY) ==
        WPEARL_CATALOG_DIRTY);
    uint8_t zero16[16] = { 0 };
    uint8_t u1[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
    uint8_t u2[16] = { 16,15,14,13,12,11,10,9,8,7,6,5,4,3,2,1 };
    assert(wpearl_uuid_is_zero(zero16));
    assert(!wpearl_uuid_is_zero(u1));
    assert(!wpearl_catacomb_uuid_needs_persist(false, zero16, zero16));
    assert(wpearl_catacomb_uuid_needs_persist(false, zero16, u1));
    assert(!wpearl_catacomb_uuid_needs_persist(true, u1, u1));
    assert(wpearl_catacomb_uuid_needs_persist(true, u1, u2));
}

static void check_sks(void)
{
    /* not queried or no passcode => unavailable */
    assert(wpearl_sks_lockout_state(false, 0, 0, false, true, true) == WPEARL_SKS_UNAVAILABLE);
    assert(wpearl_sks_lockout_state(true, WPEARL_AKS_FLAG_NO_PIN, 0, false, true, true) ==
        WPEARL_SKS_UNAVAILABLE);
    /* before first unlock */
    assert(wpearl_sks_lockout_state(true, 0, 0, false, true, true) ==
        WPEARL_SKS_BEFORE_FIRST_UNLOCK);
    /* healthy after first unlock */
    uint32_t st = wpearl_sks_lockout_state(true,
        WPEARL_AKS_FLAG_BEEN_UNLOCKED, 0, false, true, true);
    assert(st == (WPEARL_SKS_UNLOCK_AVAILABLE | WPEARL_SKS_APPLE_PAY_AVAILABLE));
    assert(st == 0x208u);
    assert(!wpearl_sks_is_locked_out(st));
    /* passcode lockout (backoff / threshold) */
    st = wpearl_sks_lockout_state(true, WPEARL_AKS_FLAG_BEEN_UNLOCKED | WPEARL_AKS_FLAG_THRESHOLD,
        0, false, true, true);
    assert(st == WPEARL_SKS_PASSCODE_LOCKOUT && wpearl_sks_is_locked_out(st));
    st = wpearl_sks_lockout_state(true, WPEARL_AKS_FLAG_BEEN_UNLOCKED, 30, false, true, true);
    assert((st & WPEARL_SKS_PASSCODE_LOCKOUT) != 0u);
    /* bio lockout alone */
    st = wpearl_sks_lockout_state(true, WPEARL_AKS_FLAG_BEEN_UNLOCKED, 0, true, true, true);
    assert(st == WPEARL_SKS_BIO_LOCKOUT && wpearl_sks_is_locked_out(st));
    /* both */
    st = wpearl_sks_lockout_state(true, WPEARL_AKS_FLAG_BEEN_UNLOCKED, 5, true, true, true);
    assert(st == (WPEARL_SKS_PASSCODE_LOCKOUT | WPEARL_SKS_BIO_LOCKOUT));
    /* disabled unlock removes the unlock-available bit */
    st = wpearl_sks_lockout_state(true, WPEARL_AKS_FLAG_BEEN_UNLOCKED, 0, false, false, true);
    assert((st & WPEARL_SKS_UNLOCK_AVAILABLE) == 0u);
    assert((st & WPEARL_SKS_APPLE_PAY_AVAILABLE) != 0u);
}

static void check_selection(void)
{
    uint8_t uuid[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
    uint8_t other[16] = { 9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9 };
    /* no selection blob => allow anything */
    assert(wpearl_selection_allows(NULL, 0, 501u, uuid));
    assert(wpearl_selection_allows((const uint8_t *)"", 3, 501u, uuid));
    /* empty list => allow */
    uint32_t zero = 0;
    assert(wpearl_selection_allows((const uint8_t *)&zero, sizeof(zero), 501u, uuid));
    /* explicit matching identity */
    struct { uint32_t count; struct wpearl_ident id; } one;
    one.count = 1;
    one.id.uid = 501u;
    memcpy(one.id.uuid, uuid, 16);
    assert(wpearl_selection_allows((const uint8_t *)&one, sizeof(one), 501u, uuid));
    assert(!wpearl_selection_allows((const uint8_t *)&one, sizeof(one), 501u, other));
    /* wildcard uid still requires the uuid to match */
    one.id.uid = 0xffffffffu;
    assert(wpearl_selection_allows((const uint8_t *)&one, sizeof(one), 501u, uuid));
    assert(!wpearl_selection_allows((const uint8_t *)&one, sizeof(one), 501u, other));
    /* two-entry list, second matches */
    struct { uint32_t count; struct wpearl_ident ids[2]; } two;
    two.count = 2;
    two.ids[0].uid = 502u;
    memcpy(two.ids[0].uuid, other, 16);
    two.ids[1].uid = 501u;
    memcpy(two.ids[1].uuid, uuid, 16);
    assert(wpearl_selection_allows((const uint8_t *)&two, sizeof(two), 501u, uuid));
}

static void check_identity_blob(void)
{
    uint8_t uuid[16] = { 0xaa,0xbb,0xcc,0xdd,1,2,3,4,5,6,7,8,9,10,11,12 };
    uint8_t blob[WPEARL_IDENTITY_BLOB_SIZE];
    uint32_t uid = 0;
    uint8_t out[16];
    memset(out, 0, sizeof(out));
    wpearl_identity_blob_encode(501u, uuid, blob);
    assert(blob[0] == 'W' && blob[7] == '\0');
    assert(wpearl_identity_blob_decode(blob, sizeof(blob), &uid, out));
    assert(uid == 501u && memcmp(out, uuid, 16) == 0);
    /* wrong length rejected */
    assert(!wpearl_identity_blob_decode(blob, sizeof(blob) - 1u, &uid, out));
    assert(!wpearl_identity_blob_decode(NULL, sizeof(blob), &uid, out));
    /* crc tamper rejected */
    blob[20] ^= 0x01u;
    assert(!wpearl_identity_blob_decode(blob, sizeof(blob), &uid, out));
    blob[20] ^= 0x01u;
    /* magic tamper rejected */
    blob[0] = 'X';
    assert(!wpearl_identity_blob_decode(blob, sizeof(blob), &uid, out));
    blob[0] = 'W';
    /* version tamper rejected */
    blob[8] = 9;
    assert(!wpearl_identity_blob_decode(blob, sizeof(blob), &uid, out));
    blob[8] = WPEARL_IDENTITY_BLOB_VERSION;
    /* zero uuid rejected if crc fixed */
    uint8_t zero_uuid[16] = { 0 };
    uint8_t zblob[WPEARL_IDENTITY_BLOB_SIZE];
    wpearl_identity_blob_encode(501u, zero_uuid, zblob);
    assert(!wpearl_identity_blob_decode(zblob, sizeof(zblob), &uid, out));
    /* invalid uid rejected if crc fixed */
    uint8_t ublob[WPEARL_IDENTITY_BLOB_SIZE];
    wpearl_identity_blob_encode(1u, uuid, ublob);
    assert(!wpearl_identity_blob_decode(ublob, sizeof(ublob), &uid, out));
}

static void check_face_tap_abi_and_codec(void)
{
    /* Exact ABI parity with xnu/files/bsd/sys/annibale_camera.h */
    assert(sizeof(struct waffle_face_tap_header) == WAFFLE_FACE_TAP_HEADER_SIZE);
    assert(sizeof(struct wftap_cam_frame) == sizeof(struct annibale_camera_frame));
    assert(sizeof(struct wftap_cam_command) == sizeof(struct annibale_camera_command));
    assert(sizeof(struct wftap_cam_info) == sizeof(struct annibale_camera_info));
    assert(sizeof(struct wftap_cam_profile) == sizeof(struct annibale_camera_profile));
    assert(sizeof(struct wftap_cam_capture) == sizeof(struct annibale_camera_capture));
    assert((unsigned long)WFTAP_CAMIOC_G_INFO == (unsigned long)CAMIOC_G_INFO);
    assert((unsigned long)WFTAP_CAMIOC_CAPTURE == (unsigned long)CAMIOC_CAPTURE);
    assert(WFTAP_CAM_FRONT_PROFILE_BYTES == ANNIBALE_CAMERA_FRONT_PROFILE_BYTES);
    assert(WFTAP_CAM_INFO_NATIVE_PROFILE == ANNIBALE_CAM_INFO_FLAG_NATIVE_PROFILE);
    assert(WFTAP_CAM_INFO_FRONT_MODE4 == ANNIBALE_CAM_INFO_FLAG_FRONT_MODE4);

    /* Tap target dims & header encode/validate/tamper */
    uint32_t dw = 0, dh = 0;
    wftap_target_dims(1280u, 960u, &dw, &dh);
    assert(dw == 320u && dh == 240u);
    wftap_target_dims(3280u, 2464u, &dw, &dh);
    assert(dw == 320u && dh == 240u);

    struct waffle_face_tap_header hdr;
    wftap_header_encode(&hdr, 320u, 240u, 42u, 123456u, WAFFLE_FACE_TAP_SENSOR_FRONT);
    size_t total = sizeof(hdr) + 320u * 240u * 4u;
    assert(wftap_header_valid(&hdr, total));
    assert(!wftap_header_valid(&hdr, total - 1u));
    hdr.seq ^= 1u;
    assert(!wftap_header_valid(&hdr, total));
    hdr.seq ^= 1u;
    assert(wftap_header_valid(&hdr, total));

    /* Capture completion helper */
    struct wftap_cam_capture cap;
    memset(&cap, 0, sizeof(cap));
    cap.state = WFTAP_CAM_CAPTURE_STREAMING;
    cap.flags = WFTAP_CAM_CAPTURE_BUF_DONE | WFTAP_CAM_CAPTURE_ADDR_MATCH;
    assert(wftap_cam_capture_has_frame(&cap));
    cap.error = 5u;
    assert(!wftap_cam_capture_has_frame(&cap));

    /* BGRA and NV12 (8-bit & 10-bit) downsamplers */
    uint8_t src_bgra[64 * 64 * 4];
    for (size_t i = 0; i < sizeof(src_bgra); i += 4) {
        src_bgra[i + 0] = 0x10u; src_bgra[i + 1] = 0x80u;
        src_bgra[i + 2] = 0xe0u; src_bgra[i + 3] = 0xffu;
    }
    uint8_t dst_bgra[32 * 32 * 4];
    assert(wftap_downsample_bgra(src_bgra, 64u * 4u, 64u, 64u, dst_bgra, 32u, 32u));
    assert(dst_bgra[0] == 0x10u && dst_bgra[1] == 0x80u && dst_bgra[2] == 0xe0u && dst_bgra[3] == 0xffu);

    uint8_t y8[64 * 64], uv8[32 * 64];
    memset(y8, 180, sizeof(y8));
    memset(uv8, 128, sizeof(uv8));
    memset(dst_bgra, 0, sizeof(dst_bgra));
    assert(wftap_downsample_nv12(y8, 64u, uv8, 64u, false, false, 64u, 64u, dst_bgra, 32u, 32u));
    assert(dst_bgra[0] == 180u && dst_bgra[1] == 180u && dst_bgra[2] == 180u && dst_bgra[3] == 255u);

    uint16_t y10[64 * 64], uv10[32 * 64];
    for (size_t i = 0; i < 64 * 64; i++) y10[i] = (uint16_t)(200u << 8);
    for (size_t i = 0; i < 32 * 64; i++) uv10[i] = (uint16_t)(128u << 8);
    assert(wftap_downsample_nv12((const uint8_t *)y10, 64u * 2u, (const uint8_t *)uv10, 64u * 2u,
        true, false, 64u, 64u, dst_bgra, 32u, 32u));
    assert(dst_bgra[0] == 200u && dst_bgra[1] == 200u && dst_bgra[2] == 200u);

    /* Synthetic MIPI RAW10 -> BGRA across all 4 Bayer patterns */
    const uint32_t rw = 64u, rh = 48u, rstride = (rw / 4u) * 5u;
    uint8_t raw[48u * 80u];
    memset(raw, 0, sizeof(raw));
    for (uint32_t y = 0; y < rh; y++) {
        uint8_t *row = raw + (size_t)y * rstride;
        for (uint32_t x = 0; x < rw; x += 4u) {
            uint16_t p = 264u; /* 200 above black=64 */
            uint8_t *g = row + (size_t)(x >> 2) * 5u;
            g[0] = (uint8_t)(p >> 2); g[1] = (uint8_t)(p >> 2);
            g[2] = (uint8_t)(p >> 2); g[3] = (uint8_t)(p >> 2);
            g[4] = (uint8_t)((p & 3u) | ((p & 3u) << 2) | ((p & 3u) << 4) | ((p & 3u) << 6));
        }
    }
    uint8_t raw_out[32 * 24 * 4];
    for (uint32_t bayer = 0; bayer < 4u; bayer++) {
        float mg = 0.0f, bg = 0.0f;
        memset(raw_out, 0, sizeof(raw_out));
        assert(wftap_raw10_to_bgra(raw, rstride, rw, rh, bayer, 64u, raw_out, 32u, 24u, &mg, &bg));
        assert(fabsf(mg - 200.0f) < 1.5f);
        assert(raw_out[0] > 90u && raw_out[1] > 90u && raw_out[2] > 90u && raw_out[3] == 255u);
    }

    /* Bounded AE controller: dark -> increase, bright -> decrease, target -> deadband */
    uint32_t nl = 0, ng = 0, nfl = 0;
    assert(wftap_compute_ae(200u, 1024u, 1024u, 16384u, 2500u, 10000u, 24u, 30.0f, 80.0f, 64u,
        &nl, &ng, &nfl));
    assert(nl > 200u);
    assert(wftap_compute_ae(1000u, 4096u, 1024u, 16384u, 2500u, 10000u, 24u, 600.0f, 920.0f, 64u,
        &nl, &ng, &nfl));
    assert((uint64_t)nl * ng < 1000ULL * 4096ULL);
    assert(!wftap_compute_ae(500u, 1024u, 1024u, 16384u, 2500u, 10000u, 24u, 173.0f, 400.0f, 64u,
        &nl, &ng, &nfl));
}

static void check_face_embed(void)
{
    assert(WFFACE_EMBED_DIM == 576u);
    assert(WFFACE_EMBED_BLOB_SIZE == 16u + 576u * 4u + 4u);
    assert(WFFACE_EMBED_THRESHOLD > 0.25f && WFFACE_EMBED_THRESHOLD < 0.65f);

    /* EXIF 1/3/6/8 bilinear coordinate mapping exactness on 4x3 synthetic BGRA. */
    uint8_t tiny[3u * 4u * 4u];
    for (uint32_t y = 0; y < 3u; y++) {
        for (uint32_t x = 0; x < 4u; x++) {
            uint8_t *p = tiny + ((size_t)y * 4u + x) * 4u;
            p[0] = (uint8_t)(x * 60u);
            p[1] = (uint8_t)(y * 80u);
            p[2] = (uint8_t)(10u + y * 40u + x * 10u);
            p[3] = 255u;
        }
    }
    float r = 0, g = 0, b = 0;
    /* orient=1: (0,0) -> (0,0) */
    wfemb_sample_oriented_bgra(tiny, 16u, 4u, 3u, 1u, 0.0f, 0.0f, &r, &g, &b);
    assert(fabsf(b - 0.0f) < 1e-4f && fabsf(g - 0.0f) < 1e-4f);
    /* orient=3: (0,0) -> (w-1, h-1) = (3,2) */
    wfemb_sample_oriented_bgra(tiny, 16u, 4u, 3u, 3u, 0.0f, 0.0f, &r, &g, &b);
    assert(fabsf(b * 255.0f - 180.0f) < 0.5f && fabsf(g * 255.0f - 160.0f) < 0.5f);
    /* orient=6 (90 CW): (0,0) -> (0, h-1) = (0,2) */
    wfemb_sample_oriented_bgra(tiny, 16u, 4u, 3u, 6u, 0.0f, 0.0f, &r, &g, &b);
    assert(fabsf(b * 255.0f - 0.0f) < 0.5f && fabsf(g * 255.0f - 160.0f) < 0.5f);
    /* orient=8 (90 CCW): (0,0) -> (w-1, 0) = (3,0) */
    wfemb_sample_oriented_bgra(tiny, 16u, 4u, 3u, 8u, 0.0f, 0.0f, &r, &g, &b);
    assert(fabsf(b * 255.0f - 180.0f) < 0.5f && fabsf(g * 255.0f - 0.0f) < 0.5f);

    /* Synthetic textured BGRA buffers: illumination scaling stays close,
     * structurally distinct face pattern separates cleanly. */
    const uint32_t W = 128u, H = 128u;
    uint8_t *imgA = (uint8_t *)calloc(W * H * 4u, 1u);
    uint8_t *imgADark = (uint8_t *)calloc(W * H * 4u, 1u);
    uint8_t *imgB = (uint8_t *)calloc(W * H * 4u, 1u);
    assert(imgA && imgADark && imgB);
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            float fx = ((float)x - 64.0f) / 32.0f;
            float fy = ((float)y - 64.0f) / 32.0f;
            float patA = 0.5f + 0.25f * sinf(fx * 5.0f) * cosf(fy * 4.0f) + 0.15f * cosf((fx + fy) * 3.0f);
            float patB = 0.5f + 0.25f * cosf(fx * 7.0f + 1.2f) * sinf(fy * 6.0f - 0.8f) - 0.15f * sinf((fx - fy) * 4.0f);
            uint8_t va = (uint8_t)(patA * 220.0f + 20.0f);
            uint8_t vaR = (uint8_t)(va > 20 ? va - 10 : va);
            uint8_t vb = (uint8_t)(patB * 220.0f + 20.0f);
            size_t off = ((size_t)y * W + x) * 4u;
            imgA[off] = va; imgA[off + 1] = va; imgA[off + 2] = vaR; imgA[off + 3] = 255u;
            imgADark[off] = (uint8_t)((va * 9u) / 20u);
            imgADark[off + 1] = (uint8_t)((va * 9u) / 20u);
            imgADark[off + 2] = (uint8_t)((vaR * 9u) / 20u);
            imgADark[off + 3] = 255u;
            imgB[off] = vb; imgB[off + 1] = (uint8_t)(vb > 20 ? vb - 15 : vb); imgB[off + 2] = vb; imgB[off + 3] = 255u;
        }
    }
    struct wfface_landmarks_norm lm;
    memset(&lm, 0, sizeof(lm));
    lm.mask = WFFACE_LM_LEFT_EYE | WFFACE_LM_RIGHT_EYE | WFFACE_LM_NOSE | WFFACE_LM_OUTER_LIPS;
    lm.left_eye[0] = 0.40f; lm.left_eye[1] = 0.44f;
    lm.right_eye[0] = 0.60f; lm.right_eye[1] = 0.44f;
    lm.nose[0] = 0.50f; lm.nose[1] = 0.54f;
    lm.outer_lips[0] = 0.50f; lm.outer_lips[1] = 0.68f;

    float vA[WFFACE_EMBED_DIM], vAD[WFFACE_EMBED_DIM], vB[WFFACE_EMBED_DIM];
    assert(wfface_embed_from_bgra(imgA, W * 4u, W, H, 1u, 0.2f, 0.2f, 0.6f, 0.6f, &lm, vA));
    assert(wfface_embed_from_bgra(imgADark, W * 4u, W, H, 1u, 0.2f, 0.2f, 0.6f, 0.6f, &lm, vAD));
    assert(wfface_embed_from_bgra(imgB, W * 4u, W, H, 1u, 0.2f, 0.2f, 0.6f, 0.6f, &lm, vB));
    float dSelf = wfface_embed_distance(vA, vA);
    float dDark = wfface_embed_distance(vA, vAD);
    float dDiff = wfface_embed_distance(vA, vB);
    assert(dSelf < 1e-4f);
    assert(dDark < 0.15f);
    assert(dDiff > 0.70f);

    /* Blob encode / decode / CRC tamper / NaN / zero-norm rejection */
    uint8_t blob[WFFACE_EMBED_BLOB_SIZE];
    float dec[WFFACE_EMBED_DIM];
    wfface_embed_blob_encode(vA, blob);
    assert(wfface_embed_blob_decode(blob, sizeof(blob), dec));
    assert(wfface_embed_distance(vA, dec) < 1e-6f);
    assert(!wfface_embed_blob_decode(blob, sizeof(blob) - 1u, dec));
    blob[32] ^= 0x80u;
    assert(!wfface_embed_blob_decode(blob, sizeof(blob), dec));
    blob[32] ^= 0x80u;
    assert(wfface_embed_blob_decode(blob, sizeof(blob), dec));

    float zeros[WFFACE_EMBED_DIM];
    memset(zeros, 0, sizeof(zeros));
    wfface_embed_blob_encode(zeros, blob);
    assert(!wfface_embed_blob_decode(blob, sizeof(blob), dec));

    free(imgA);
    free(imgADark);
    free(imgB);
}

static void check_anfr_codec_and_enroll_cluster(void)
{
    /* ANFR 128-dim vector encode/decode/distance/tamper */
    float va[128], vb[128];
    double na = 0.0, nb = 0.0;
    for (int i = 0; i < 128; i++) {
        va[i] = sinf((float)(i + 1) * 0.17f);
        vb[i] = cosf((float)(i + 1) * 0.23f);
        na += (double)va[i] * va[i];
        nb += (double)vb[i] * vb[i];
    }
    for (int i = 0; i < 128; i++) {
        va[i] /= (float)sqrt(na);
        vb[i] /= (float)sqrt(nb);
    }
    uint8_t blob[WFFACE_ANFR_BLOB_HEADER + 128u * 4u + 4u];
    size_t sz = wfface_anfr_blob_encode(3737841669ULL, va, 128u, blob, sizeof(blob));
    assert(sz == sizeof(blob));
    float dec[128];
    uint64_t rev = 0;
    uint32_t dim = 0;
    assert(wfface_anfr_blob_decode(blob, sz, &rev, dec, 128u, &dim));
    assert(rev == 3737841669ULL && dim == 128u);
    assert(wfface_anfr_distance(va, dec, 128u) < 1e-6f);
    assert(wfface_anfr_distance(va, vb, 128u) > 0.80f);
    /* tamper CRC rejected */
    blob[40] ^= 0x04u;
    assert(!wfface_anfr_blob_decode(blob, sz, &rev, dec, 128u, &dim));
    blob[40] ^= 0x04u;
    assert(wfface_anfr_blob_decode(blob, sz, &rev, dec, 128u, &dim));
    /* zero vector refused at encode */
    float z[128];
    memset(z, 0, sizeof(z));
    assert(wfface_anfr_blob_encode(3u, z, 128u, blob, sizeof(blob)) == 0u);

    /* Enrollment cluster anchor-slide policy:
     * 1st blurred anchor -> 3 consecutive disagreements slide anchor cleanly;
     * once confirmed (>= 2 samples), outliers are permanently rejected. */
    struct wpearl_enroll_thresholds thr;
    wpearl_enroll_thresholds_for_kind(WPEARL_PRINT_KIND_ANFR, &thr);
    struct wpearl_enroll_cluster_state st;
    wpearl_enroll_cluster_init(&st);
    assert(wpearl_enroll_cluster_step(&st, &thr, 0u, 0.0f, 0.0f, false, 1000) ==
        WPEARL_ENROLL_ACCEPT);
    assert(wpearl_enroll_cluster_step(&st, &thr, 1u, 0.72f, 0.72f, false, 1200) ==
        WPEARL_ENROLL_REJECT_OUTLIER);
    assert(wpearl_enroll_cluster_step(&st, &thr, 1u, 0.75f, 0.75f, false, 1400) ==
        WPEARL_ENROLL_REJECT_OUTLIER);
    assert(wpearl_enroll_cluster_step(&st, &thr, 1u, 0.70f, 0.70f, false, 1600) ==
        WPEARL_ENROLL_REPLACE_ANCHOR);
    /* Near-duplicate right away skipped unless new pose sector or steady_ms elapsed */
    assert(wpearl_enroll_cluster_step(&st, &thr, 1u, 0.01f, 0.01f, false, 1700) ==
        WPEARL_ENROLL_SKIP_DUP);
    assert(wpearl_enroll_cluster_step(&st, &thr, 1u, 0.01f, 0.01f, true, 1750) ==
        WPEARL_ENROLL_ACCEPT);
    /* Once count == 2 (confirmed), 4 consecutive impostor frames never replace anchor */
    for (int k = 0; k < 4; k++) {
        assert(wpearl_enroll_cluster_step(&st, &thr, 2u, 0.85f, 0.85f, false, 2000 + k * 200) ==
            WPEARL_ENROLL_REJECT_OUTLIER);
    }
    /* Steady fallback accepts after steady_ms */
    assert(wpearl_enroll_cluster_step(&st, &thr, 2u, 0.01f, 0.01f, false, 2500) ==
        WPEARL_ENROLL_ACCEPT);

    /* Pose sector ring coverage */
    assert(wpearl_pose_sector_from_angles(0.0f, 0.0f) == -1);
    assert(wpearl_pose_sector_from_angles(0.25f, 0.0f) == 0);
    assert(wpearl_pose_sector_from_angles(0.0f, 0.25f) == 2);
    assert(wpearl_pose_sector_from_angles(-0.25f, 0.0f) == 4);
    assert(wpearl_pose_sector_from_angles(0.0f, -0.25f) == 6);

    /* 23G90 Pearl enrollUpdate: 59-byte packet & pill-ring angle roundtrip */
    struct wpearl_enroll_node_info node;
    wpearl_enroll_node_init(&node, 100u, true, false, -20.0f, 0.0f, 0.0f, 7u, true, 0x05u);
    assert(node.rows == 3u && node.cols == 3u);
    assert(node.percentage_completed == 100u);
    assert((node.ps.status_bits & WPEARL_PS_NO_FACE) == 0u);
    assert(node.ps.distance_mm == 350u && node.ps.frame_number == 7u);
    assert(node.poses[WPEARL_POSE_CENTER_IDX] == WPEARL_POSE_BIN_COMPLETE);
    assert(node.poses[5] == WPEARL_POSE_BIN_COMPLETE && node.poses[1] == WPEARL_POSE_BIN_COMPLETE);
    assert(node.poses[0] == 0u);
    wpearl_enroll_node_init(&node, 0u, false, false, -20.0f, 0.0f, 0.0f, 8u, false, 0u);
    assert((node.ps.status_bits & WPEARL_PS_NO_FACE) != 0u);
    assert(node.poses[WPEARL_POSE_CENTER_IDX] == 0u);

    assert(wpearl_ring_bin_from_pitch_yaw(WPEARL_NEUTRAL_PITCH_DEG, 0.0f) == -1);
    for (unsigned b = 0; b < WPEARL_RING_BINS; b++) {
        double ang = ((double)b + 0.5) * (6.283185307179586 / (double)WPEARL_RING_BINS);
        float pDeg = 0.0f, yDeg = 0.0f;
        wpearl_ring_angle_to_pitch_yaw(ang, 16.0f, &pDeg, &yDeg);
        assert(wpearl_ring_bin_from_pitch_yaw(pDeg, yDeg) == (int)b);
    }
}

int main(void)
{
    check_structs();
    check_sks();
    check_selection();
    check_identity_blob();
    check_face_tap_abi_and_codec();
    check_face_embed();
    check_anfr_codec_and_enroll_cluster();
    return 0;
}
"""


def run_host_c(suffix: str, extra_flags):
    with tempfile.TemporaryDirectory(prefix="bkdm-policy-") as td:
        c = Path(td) / ("harness" + suffix)
        exe = Path(td) / "harness"
        c.write_text(C_HARNESS)
        cmd = ["xcrun", "--sdk", "macosx", "clang", "-O1", "-g",
               "-Wall", "-Wextra", "-Werror", "-Wshadow",
               "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
               "-I", str(SRC), "-I", str(CAM_H.parent)] + list(extra_flags) + [str(c), "-o", str(exe)]
        subprocess.run(cmd, check=True)
        subprocess.run([str(exe)], check=True)


def test_policy_host():
    run_host_c(".c", ["-std=c11"])
    run_host_c(".cc", ["-x", "c++", "-std=c++17"])


def test_header_parity():
    hdr = FACE_H.read_text()
    assert '#define ANNIBALE_FACE_DAEMON_PATH       "/annibale/bin/waffle_faced"' in hdr
    assert '#define ANNIBALE_FACE_BIOMETRICKITD_PATH "/usr/libexec/biometrickitd"' in hdr
    assert '#define ANNIBALE_FACE_PEARLD_PATH       "/annibale/bin/waffle_pearld"' in hdr
    assert '#define ANNIBALE_FACE_IDENTITY_PATH     "/private/var/waffle_anisetted/face/bkdm-identity.bin"' in hdr
    assert '#define ANNIBALE_FACE_TEMPLATE_PATH     "/private/var/waffle_anisetted/face/uid-501.bin"' in hdr
    assert "void annibale_face_prime_bio_hash(void);" in hdr
    assert "bool annibale_face_current_bio_hash(uint8_t out_hash[32]);" in hdr
    c = FACE_C.read_text()
    assert "ANNIBALE_FACE_BIOMETRICKITD_PATH" in c
    assert "ANNIBALE_FACE_PEARLD_PATH" in c
    assert "face_trusted_paths[]" in c
    assert "vnode_lookup(face_trusted_paths[i], VNODE_LOOKUP_NOFOLLOW_ANY" in c
    assert "annibale_face_prime_bio_hash(void)" in c
    assert "annibale_face_current_bio_hash(uint8_t out_hash[32])" in c
    assert "face_hash_lock" in c
    assert "SHA256_Update(&sctx, blob + 12u, 20u);" in c
    for rel in (
        "xnu/files/iokit/Kernel/MiniAKSV2Storage.h",
        "xnu/files/iokit/Kernel/MiniAppleCredentialManager.cpp",
        "xnu/files/iokit/Kernel/MiniAppleKeyStore.cpp",
    ):
        ks = (ROOT / rel).read_text()
        assert "annibale_face.h" in ks, rel
        assert "annibale_face_prime_bio_hash()" in ks, rel
    assert "annibale_face_current_bio_hash(hash)" in (
        ROOT / "xnu/files/iokit/Kernel/MiniAKSV2Storage.h"
    ).read_text()
    assert "annibale_face_current_bio_hash(out_hash)" in (
        ROOT / "xnu/files/iokit/Kernel/MiniAppleCredentialManager.cpp"
    ).read_text()


def test_plugin_static():
    s = PLUGIN.read_text()
    for tok in (
        '#import "waffle_bkdm_private.h"',
        '#include "waffle_bkdm_policy.h"',
        '#include "waffle_face_core.h"',
        "@interface WafflePearlXPCServer : BiometricKitXPCServer",
        "initWithFaceFD:",
        "performEnrollCommand:",
        "performMatchCommand:",
        "performPresenceDetectCommand:",
        "performCancelCommand",
        "performGetIdentitiesListCommand:",
        "performGetIdentityRecordsCommand:",
        "performGetBioDeviceListCommand:",
        "performGetFreeIdentityCountCommand:",
        "group:(const void *)group",
        "performGetSKSLockStateCommand:",
        "performGetDeviceHardwareStateCommand:",
        "performRequestMaxIdentityCountCommand:",
        "performGetTemplatesValidityCommand:",
        "performGetBiometrickitdInfoCommand:",
        "performIsXARTAvailableCommand:",
        "performRemoveIdentityCommand:",
        "performRemoveUserDataCommand:",
        "performDropUnlockTokenCommand",
        "performDisplayStatusChangedCommand:",
        "performForceBioLockoutCommand:",
        "performGetLastMatchEventCommand:",
        "performGetProtectedConfigCommand:",
        "performSetProtectedConfigCommand:",
        "initMatchOperation:",
        "filter:(NSDictionary *)filter",
        "WPEARL_IDENTITY_TYPE_FACE",
        "WPEARL_ACCOUNT_UID",
        "wf_face_match_ext(",
        "wf_face_match_ext(uid, armUnlock",
        "wf_save_templates(",
        "wf_templates_for(",
        "wf_inspect_frame(",
        "wf_best_distance(",
        "wf_face_drop()",
        "BKDMInitialize",
        "BKDMTerminate",
        'extern "C"',
        'sel_registerName("initWithMachServiceName:")',
        '@"com.apple.pearld"',
        '@"com.apple.biometrickitd"',
        "return ENODEV;",
        "AppleKeyStore",
        "WPEARL_AKS_SELECTOR_GET_LOCK_STATE",
        "wpearl_selection_allows(",
        "wpearl_sks_lockout_state(",
        "WPEARL_STATUS_ENROLL_PROGRESS",
        "wpearl_enroll_node_init(",
        "wpearl_ring_angle_to_pitch_yaw(",
        "wpearl_ring_bin_from_pitch_yaw(",
        "enrollUpdate:",
        "suspendEnrollment:",
        "WPEARL_ENROLL_COMPLETE_SETTLE_MS",
        "@\"BKEnrollDetailGlassesDetected\"",
        "WPEARL_IDENTITY_FILE",
        "wpearl_identity_blob_decode",
        "wpearl_identity_blob_encode",
        "@\"BKMatchDetailLockoutState\"",
        "@\"BKMatchDetailUnlocked\"",
        "@\"BKMatchDetailCredentialAdded\"",
        "@\"BKMatchDetailResultIgnored\"",
        "forCredentialSet",
        "preparePearlCatalog",
        "publishEnrolledIdentity:",
        "loadCatacombForUser:",
        "performPrepareSaveCatacombCommand:",
        "performCompleteSaveCatacombCommand:",
        "performConfirmSaveCatacombCommand:",
        "performLoadCatacombCommand:",
        "performNoCatacombCommand:",
        "savePersistedConfig",
        "wf_touch_tap_request()",
    ):
        assert tok in s, tok
    # Credential set passes the ACM context through to the kernel gate.
    assert "acmData.length <= WFFACE_MAX_ACM_CTX" in s
    assert "wf_face_drop()" in s
    # Never send enrollResult:nil; BiometricKitUI BKUILegacyOperationsHandler asserts non-nil.
    assert "[client enrollResult:nil" not in s
    assert "WPEARL_STATUS_ENROLL_FAILED" in s
    assert "WPEARL_STATUS_ENROLL_TIMEOUT" in s
    # The plugin must not bypass the kernel gate by touching AKS directly for unlock.
    assert "MiniAppleKeyStoreArmBioUnlock" not in s
    # No embedded private headers beyond the declared Biometric stubs.
    assert "PrivateFrameworks/BiometricSupport" not in s


def test_private_header():
    h = PRIVATE_H.read_text()
    for tok in (
        "@interface BiometricKitXPCServer : NSObject <NSXPCListenerDelegate>",
        "- (void)sendStatusMessage:(uint32_t)msg toClient:",
        "- (void)switchToNextBioOperation:(BOOL)stopCurrent;",
        "- (void)updateEnrollmentChangedNotification:(BOOL)enrolled;",
        "- (void)postGeneralLockoutStateNotification;",
        "- (BiometricKitIdentity *)getIdentityObjectByUserID:(uint32_t)uid UUID:(NSUUID *)uuid;",
        "- (void)addIdentityObject:(BiometricKitIdentity *)identity;",
        "- (void)removeIdentityObject:(BiometricKitIdentity *)identity;",
        "@interface BiometricKitIdentity : NSObject <NSSecureCoding, NSCopying>",
        "@interface UserProtectedConfig : NSObject",
        "@interface SystemProtectedConfig : NSObject",
        '#include "waffle_bkdm_policy.h"',
    ):
        assert tok in h, tok


def test_build_script():
    s = BUILD_SH.read_text()
    for tok in (
        "arm64e",
        "-fobjc-arc",
        "-dynamiclib -install_name /usr/lib/libBKDM1.dylib",
        '-F"$SRC/stubs"',
        "-framework BiometricSupport -framework BiometricKit",
        "-framework Vision",
        "-framework CoreImage",
        "-framework AVFoundation",
        "-framework IOKit",
        '"$SRC/waffle_face_core.mm" "$SRC/waffle_bkdm_pearl.mm"',
        '"$SRC/waffle_face_core.mm" "$SRC/waffle_bkdm_pearl.mm" "$SRC/waffle_pearld_main.mm"',
        "waffle_pearld.entitlements",
        "-Wl,-adhoc_codesign",
        "codesign --verify --strict",
        "nm -gU \"$OUT/libBKDM1.dylib\" | grep -q '_BKDMInitialize'",
        "nm -gU \"$OUT/libBKDM1.dylib\" | grep -q '_BKDMTerminate'",
        "/dev/annibale-face",
        "com.apple.pearld",
        "com.apple.BiometricKit.serverStarted",
        "shasum -a 256 \"$OUT/waffle_pearld\"",
        "shasum -a 256 \"$OUT/libBKDM1.dylib\"",
    ):
        assert tok in s, tok
    ent = (SRC / "waffle_pearld.entitlements").read_text()
    assert "kTCCServiceCamera" in ent
    assert "com.apple.camera.iokit-user-access" not in ent
    assert "nonstandard-client" not in ent
    main_mm = (SRC / "waffle_pearld_main.mm").read_text()
    assert "BKDMInitialize()" in main_mm
    assert "com.apple.BiometricKit.serverStarted" in main_mm
    for f in (SRC / "stubs/BiometricKit.framework/BiometricKit.tbd",
              SRC / "stubs/BiometricSupport.framework/BiometricSupport.tbd"):
        assert f.is_file(), f
        t = f.read_text()
        assert "BiometricKitXPCServer" in t or "BiometricKitIdentity" in t


def load_waffle_root():
    if "camera_profiles" not in sys.modules:
        spec = importlib.util.spec_from_file_location(
            "camera_profiles", ROOT / "tools/waffle/camera_profiles.py")
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        sys.modules["camera_profiles"] = mod
    spec = importlib.util.spec_from_file_location("waffle_root", WAFFLE_ROOT)
    mod = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(mod)
    return mod


def test_root_wiring():
    wr = load_waffle_root()
    assert wr.PEARL_DAEMON_ARTIFACT == "waffle_pearld"
    assert wr.BKDM_PLUGIN_ARTIFACT == "libBKDM1.dylib"
    assert wr.INIT_ARTIFACT == "init"
    assert wr.PEARL_LAUNCH_DAEMON_KEY == (
        "/System/Library/LaunchDaemons/com.apple.biometrickitd.pearl.plist")
    d = wr.PEARL_LAUNCH_DAEMON
    assert d["Label"] == "com.apple.biometrickitd.pearl"
    assert d["Program"] == "/annibale/bin/waffle_pearld"
    assert d["MachServices"] == {"com.apple.pearld": True, "com.apple.biometrickitd": True}
    assert "_LimitLoadToDeviceTree" not in d
    assert d["LaunchEvents"]["com.apple.notifyd.matching"][
        "com.apple.managedconfiguration.passcodechanged"]["Notification"] == (
            "com.apple.managedconfiguration.passcodechanged")
    assert d["RunAtLoad"] is True
    assert wr.KEYBAGD_LAUNCH_DAEMON_KEY == (
        "/System/Library/LaunchDaemons/com.apple.mobile.keybagd.plist")
    kd = wr.KEYBAGD_LAUNCH_DAEMON
    assert kd["Label"] == "com.apple.mobile.keybagd"
    assert kd["ProgramArguments"] == ["/usr/libexec/keybagd", "-t", "15"]
    assert kd["MachServices"] == {
        "com.apple.mobile.keybagd.mach": True,
        "com.apple.mobile.keybagd.xpc": True,
    }
    src = WAFFLE_ROOT.read_text()
    for tok in (
        "pearld_artifact = artifacts / PEARL_DAEMON_ARTIFACT",
        "bdm_artifact = artifacts / BKDM_PLUGIN_ARTIFACT",
        "lib_dir.children[bdm_artifact.name] = mkapfs.Node(",
        "init_artifact = artifacts / INIT_ARTIFACT",
        "init_node.source = staged",
        "if pearl_installed:",
        "ld[PEARL_LAUNCH_DAEMON_KEY] = dict(PEARL_LAUNCH_DAEMON)",
        "ld_dir.children[plist_name] = mkapfs.Node(",
    ):
        assert tok in src, tok


def test_init_patch():
    p = INIT_PATCH.read_text()
    assert "diff --git a/userland/src/boot/init_mount.inc b/userland/src/boot/init_mount.inc" in p
    assert '+		{ "/lib/libBKDM1.dylib", "/flash/usr/lib/libBKDM1.dylib",' in p
    assert '+		  "our Face ID BKDM plugin at /usr/lib/libBKDM1.dylib" },' in p
    assert "DIAG bundle" not in p
    tp = TAP_PATCH.read_text()
    assert "camera_device_stream.inc" in tp
    assert "waffle_face_tap.h" in tp
    assert "waffle_face_tap_maybe_publish" in tp
    assert "y_offset" in tp
    assert "face-enroll-fit" in tp
    core = CORE_MM.read_text()
    assert "startPreferTap:" in core
    assert "wf_cam_open_direct" in core
    assert "tryReadTapFrame:" in core
    assert "wftap_raw10_to_bgra" in core
    assert "wf_configure_cpu_request" in core
    assert "MLCPUComputeDevice" in core
    assert "kCIContextUseSoftwareRenderer" in core
    assert "VNImageOptionCIContext" in core
    assert "@implementation WFFacePrint" in core
    assert "VNDetectFaceLandmarksRequestRevision2" in core
    assert "wfface_embed_from_bgra" in core
    assert "wf_try_apple_faceprint" in core
    assert "VNCreateFaceprintRequest" in core
    assert "wfface_anfr_blob_encode" in core
    assert "wf_canon_orient_from_roll" in core
    assert "wf_default_threshold_for_prints" in core


def test_ci_wiring():
    s = CI_YML.read_text()
    assert "bash tools/waffle/build_waffle_bkdm.sh out" in s
    assert "python3 tools/tests/test-waffle-bkdm-pearl.py" in s
    assert "waffle_face_tap.h" in s
    m = (ROOT.parent / "scripts/mac_host_tests.py")
    if m.is_file():
        assert "waffle-bkdm-pearl" in m.read_text()


def main():
    test_policy_host()
    test_header_parity()
    test_plugin_static()
    test_private_header()
    test_build_script()
    test_root_wiring()
    test_init_patch()
    test_ci_wiring()
    print("waffle_bkdm_pearl host tests: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
