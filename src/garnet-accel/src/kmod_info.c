/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * KMOD metadata and start/stop entrypoints for org.garnet.accel.
 */
#include <mach/kmod.h>
#include <mach/mach_types.h>
#include "garnet_version.h"

#ifndef GARNET_BOOTKC_LATEBIND
#define GARNET_BOOTKC_LATEBIND 0
#endif

extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);

#if GARNET_BOOTKC_LATEBIND
extern kern_return_t garnetaccel_bootkc_start(void);
extern kern_return_t garnetaccel_bootkc_stop(void);
#else
extern kern_return_t garnetaccel_auxkc_start(void);
#endif

static kern_return_t garnetaccel_start(kmod_info_t *ki, void *data) {
    (void)ki;
    (void)data;
#if GARNET_BOOTKC_LATEBIND
    return garnetaccel_bootkc_start();
#else
    return garnetaccel_auxkc_start();
#endif
}

static kern_return_t garnetaccel_stop(kmod_info_t *ki, void *data) {
    (void)ki;
    (void)data;
#if GARNET_BOOTKC_LATEBIND
    return garnetaccel_bootkc_stop();
#else
    return KERN_SUCCESS;
#endif
}

__attribute__((visibility("default")))
KMOD_EXPLICIT_DECL(org.garnet.accel, GARNET_KEXT_VERSION_STR, _start, _stop)

__private_extern__ kmod_start_func_t *_realmain = garnetaccel_start;
__private_extern__ kmod_stop_func_t  *_antimain = garnetaccel_stop;
__private_extern__ int                _kext_apple_cc = __APPLE_CC__;
