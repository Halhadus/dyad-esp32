/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_CRYPTO_SVC_H
#define DYAD_CRYPTO_SVC_H

#include <dyad/kernel.h>

#define CSVC_KEY_NON_EXPORTABLE BIT(0)

void csvc_init(void);
int  csvc_key_import(int owner_pid, const uint8_t *key, size_t len, uint32_t flags);
int  csvc_key_get(int key_id, int caller_pid, uint8_t *out, size_t cap, size_t *len_out);
int  csvc_key_destroy(int key_id, int caller_pid);
void csvc_release_pid(int pid);
uint32_t csvc_zeroized_count(void);

/* CSPRNG-conditioned entropy pool manager (SHA-256 + forward-secret ratchet) */
int  csvc_entropy_add(uint32_t word);
int  csvc_entropy_extract(uint8_t *out, size_t len);
bool csvc_entropy_ready(void);

/* Anti-rollback monotonic version tracker (RTC-retained across sleep/reset) */
bool csvc_rollback_check(uint32_t candidate_ver);
int  csvc_rollback_advance(uint32_t new_ver);
uint32_t csvc_rollback_version(void);

/* Hardware/software known-answer self-test vectors */
int  csvc_run_kat(void);

#endif
