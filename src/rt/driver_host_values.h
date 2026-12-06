/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef DRIVER_HOST_VALUES_H
#define DRIVER_HOST_VALUES_H

#include <stdint.h>

/* The runtime half of Experimental host_value sites. Records are resolved only
 * while an Ace package is loaded; the dispatch itself is a name comparison over
 * the package's declared handlers, never a title address in generated code. */
uint32_t sr_driver_host_value(const char *handler, uint32_t address,
                              uint32_t value, uint32_t object, uint32_t aux);

#endif
