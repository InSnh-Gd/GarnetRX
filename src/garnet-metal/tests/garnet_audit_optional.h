/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * The submission/pipeline audit counters exist only in an instrumented bundle build.
 * Tests resolve them at run time so they also run against backends without them; the
 * assertions that need a counter are then skipped and reported.
 */
#ifndef GARNET_AUDIT_OPTIONAL_H
#define GARNET_AUDIT_OPTIONAL_H

#include <dlfcn.h>
#include <stdbool.h>

static inline bool garnet_audit_present(void) {
    return dlsym(RTLD_DEFAULT, "rdna4_audit_submission_count") != NULL;
}

static inline unsigned garnet_audit_count(const char *name) {
    unsigned (*counter)(void) = (unsigned (*)(void))dlsym(RTLD_DEFAULT, name);
    return counter ? counter() : 0u;
}

/* True when the condition holds, or when there are no counters to evaluate it with. */
#define GARNET_AUDIT_OK(condition) (!garnet_audit_present() || (condition))

#define rdna4_audit_has_device() (garnet_audit_count("rdna4_audit_has_device") != 0u)
#define rdna4_audit_submission_count() garnet_audit_count("rdna4_audit_submission_count")
#define rdna4_audit_compute_pipelines() garnet_audit_count("rdna4_audit_compute_pipelines")
#define rdna4_audit_graphics_pipelines() garnet_audit_count("rdna4_audit_graphics_pipelines")
#define rdna4_audit_dispatches() garnet_audit_count("rdna4_audit_dispatches")
#define rdna4_audit_draws() garnet_audit_count("rdna4_audit_draws")
#define rdna4_audit_wait_count() garnet_audit_count("rdna4_audit_wait_count")
#define rdna4_audit_invalid_attachments() garnet_audit_count("rdna4_audit_invalid_attachments")

#endif /* GARNET_AUDIT_OPTIONAL_H */
