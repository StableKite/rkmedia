// Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef EASYMEDIA_RGA_C_API_H_
#define EASYMEDIA_RGA_C_API_H_

// Rockchip's librga has shipped both "rga/<header>" and flat header layouts.
// Accept both so RKMedia can be built against vendor and distro-style SDKs.
#if defined(__has_include)
#if __has_include(<rga/im2d.h>)
#include <rga/im2d.h>
#elif __has_include(<im2d.h>)
#include <im2d.h>
#else
#error "librga im2d.h was not found"
#endif

#if __has_include(<rga/rga.h>)
#include <rga/rga.h>
#elif __has_include(<rga.h>)
#include <rga.h>
#else
#error "librga rga.h was not found"
#endif
#else
#include <rga/im2d.h>
#include <rga/rga.h>
#endif

#endif // EASYMEDIA_RGA_C_API_H_
