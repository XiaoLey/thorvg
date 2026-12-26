/*
 * Copyright (c) 2026 ThorVG project. All rights reserved.
 * SPDX-License-Identifier: MIT
 */

#ifndef _TVG_LOTTIE_IMAGE_H_
#define _TVG_LOTTIE_IMAGE_H_

#include "tvgCommon.h"
#include "thorvg_lottie.h"

struct LottieComposition;
struct LottieImage;
struct LottieLayer;

// Owns the private, bounded texture cache of one Lottie loader. Nothing is
// shared between loaders, so authorization domains and lifetimes stay isolated.
struct LottieImageManager
{
    LottieImageManager();
    ~LottieImageManager();

    tvg::Result policy(const tvg::LottieAnimation::ImagePolicy& value);
    bool repeat(const tvg::LottieAnimation::ImagePolicy& value);
    void prune();
    void missing(uint32_t asset, int32_t layer);
    bool enabled() const;
    void beginFrame(LottieComposition* comp, float frame);

    // layerToRoot maps logical asset coordinates to the root composition
    // coordinates. Returns a cached paint with one owner reference, or nullptr
    // when the image is invisible or its request failed; failures are recorded
    // in the report list.
    tvg::Paint* acquire(LottieImage* image, LottieLayer* layer, const tvg::Matrix& layerToRoot, bool isolated);

    // Returns the first blocking issue from the active frame.
    tvg::LottieAnimation::ImageIssue issue() const;
    tvg::Result result() const;
    uint32_t reports() const;
    bool report(uint32_t index, tvg::LottieAnimation::ImageReport& out) const;

    struct Impl;
private:
    Impl* impl;
};

#endif //_TVG_LOTTIE_IMAGE_H_
