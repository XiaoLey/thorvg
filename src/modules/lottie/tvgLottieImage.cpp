/*
 * Copyright (c) 2026 ThorVG project. All rights reserved.
 * SPDX-License-Identifier: MIT
 */

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#include "tvgMath.h"
#include "tvgPicture.h"
#include "tvgScene.h"
#include "tvgShape.h"
#include "tvgLottieImage.h"
#include "tvgLottieModel.h"
#include "tvgRawLoader.h"

#ifdef THORVG_PNG_LOADER_SUPPORT
#include "tvgLodePng.h"
#endif
#ifdef THORVG_JPG_LOADER_SUPPORT
#include "tvgJpgd.h"
#endif

using ImagePolicy = tvg::LottieAnimation::ImagePolicy;
using ImageIssue = tvg::LottieAnimation::ImageIssue;
using ImageReport = tvg::LottieAnimation::ImageReport;

namespace {

struct TileSpec
{
    uint32_t ownerX0, ownerY0, ownerX1, ownerY1;
    uint32_t x0, y0, x1, y1;
};

uint64_t tileBytes(const std::vector<TileSpec>& tiles)
{
    uint64_t total = 0;
    for (auto& tile : tiles) {
        auto bytes = uint64_t(tile.x1 - tile.x0) * (tile.y1 - tile.y0) * 4;
        if (bytes > std::numeric_limits<uint64_t>::max() - total) return std::numeric_limits<uint64_t>::max();
        total += bytes;
    }
    return total;
}

// Split only the requested density region. Adjacent textures overlap by one
// target texel; the holder clip gives every sample exactly one owner. The
// texture coordinates and sampling phase are derived from the full grid, so a
// tile boundary never restarts filtering.
bool makePlan(uint32_t gridW, uint32_t gridH, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
              uint32_t maxEdge, std::vector<TileSpec>& tiles)
{
    tiles.clear();
    if (!gridW || !gridH || x0 >= x1 || y0 >= y1 || x1 > gridW || y1 > gridH || !maxEdge) return false;
    auto pad = maxEdge >= 3 ? 1u : 0u;
    auto owned = maxEdge - pad * 2;
    for (auto y = y0; y < y1;) {
        auto oy1 = y + std::min(owned, y1 - y);
        for (auto x = x0; x < x1;) {
            auto ox1 = x + std::min(owned, x1 - x);
            TileSpec tile;
            tile.ownerX0 = x; tile.ownerY0 = y; tile.ownerX1 = ox1; tile.ownerY1 = oy1;
            tile.x0 = x > pad ? x - pad : 0;
            tile.y0 = y > pad ? y - pad : 0;
            tile.x1 = std::min(gridW, ox1 + pad);
            tile.y1 = std::min(gridH, oy1 + pad);
            if (tile.x1 - tile.x0 > maxEdge || tile.y1 - tile.y0 > maxEdge) return false;
            tiles.push_back(tile);
            x = ox1;
        }
        y = oy1;
    }
    return !tiles.empty();
}

bool finiteAffine(const tvg::Matrix& m)
{
    const float values[] = {m.e11, m.e12, m.e13, m.e21, m.e22, m.e23, m.e31, m.e32, m.e33};
    for (auto v : values) if (!std::isfinite(v)) return false;
    return m.e31 == 0.0f && m.e32 == 0.0f && m.e33 == 1.0f;
}

double largestSingular(const tvg::Matrix& m)
{
    // [[e11 e12],[e21 e22]] maps source columns to output columns.
    auto a = double(m.e11) * m.e11 + double(m.e21) * m.e21;
    auto c = double(m.e12) * m.e12 + double(m.e22) * m.e22;
    auto b = double(m.e11) * m.e12 + double(m.e21) * m.e22;
    auto root = std::sqrt(std::max(0.0, (a - c) * (a - c) + 4.0 * b * b));
    return std::sqrt(std::max(0.0, (a + c + root) * 0.5));
}

void hashBytes(LottieImage* image)
{
    if (image->assetHashed) return;
    // Two independent 64-bit content hashes. Assets are immutable while owned
    // by a composition; an overridden slot resets these fields.
    uint64_t a = 14695981039346656037ull;
    uint64_t b = 0x9e3779b97f4a7c15ull ^ image->asset.size;
    const auto data = reinterpret_cast<const uint8_t*>(image->asset.data);
    for (uint32_t i = 0; i < image->asset.size; ++i) {
        a = (a ^ data[i]) * 1099511628211ull;
        b ^= data[i] + 0x9e3779b97f4a7c15ull + (b << 6) + (b >> 2);
    }
    image->assetHash1 = a;
    image->assetHash2 = b;
    image->assetHashed = true;
}

#ifdef THORVG_JPG_LOADER_SUPPORT
// The baseline JPEG decoder already returns one scanline at a time. Feed
// those rows through the same premultiplied area filter as PNG; the output is
// opaque RGBA and never requires a source-sized decoded allocation.
uint32_t* decodeJpegRegion(const char* data, uint32_t size, uint32_t srcW, uint32_t srcH,
                           uint32_t gridW, uint32_t gridH, uint32_t rx, uint32_t ry, uint32_t rw, uint32_t rh,
                           uint64_t budget, bool (*cancelled)(const void*), const void* context,
                           uint64_t& temporaryPeak, unsigned& error)
{
    struct ResultCode { enum : unsigned {Corrupt = 1, Unsupported = 0x80000003u, Cancelled = 0x80000002u, Budget = 0x80000004u}; };
    temporaryPeak = 0;
    error = 0;
    int dw = 0, dh = 0;
    auto decoder = jpgdHeader(data, static_cast<int>(size), &dw, &dh);
    if (!decoder || dw <= 0 || dh <= 0 || uint32_t(dw) != srcW || uint32_t(dh) != srcH) {
        jpgdDelete(decoder);
        error = ResultCode::Unsupported;
        return nullptr;
    }
    if (jpgdBeginDecoding(decoder) != 0) {
        jpgdDelete(decoder);
        error = ResultCode::Corrupt;
        return nullptr;
    }

    // The decoder's MCU buffers are internal; reserve a conservative fixed
    // share plus a per-sample allowance before adding our own row workspace.
    auto overhead = (uint64_t(1) << 20) + uint64_t(srcW) * 64;
    auto needed = overhead + uint64_t(srcW) * 4 + (uint64_t(rw) + 1) * sizeof(size_t) +
                  uint64_t(srcW) * 2 * sizeof(float) + uint64_t(rw) * 20 * sizeof(float);
    // Tap weights are bounded by source pixels in the requested slice plus two
    // per output column; reserve exactly enough before counting them.
    if (needed > budget) {
        jpgdDelete(decoder);
        error = ResultCode::Budget;
        temporaryPeak = overhead;
        return nullptr;
    }

    auto out = static_cast<uint32_t*>(tvg::malloc(uint64_t(rw) * rh * sizeof(uint32_t)));
    auto row = static_cast<uint8_t*>(tvg::malloc(uint64_t(srcW) * 4));
    auto offsets = static_cast<size_t*>(tvg::malloc((uint64_t(rw) + 1) * sizeof(size_t)));
    auto horizontal = static_cast<float*>(tvg::malloc(uint64_t(rw) * 4 * sizeof(float)));
    auto accumulator = static_cast<float*>(tvg::malloc(uint64_t(rw) * 8 * sizeof(float)));
    size_t taps = 0;
    float* weights = nullptr;
    for (unsigned jj = 0; jj < rw; ++jj) {
        auto j = uint64_t(rx) + jj;
        auto first = j * srcW / gridW;
        auto end = ((j + 1) * srcW + gridW - 1) / gridW;
        taps += static_cast<size_t>(end - first);
    }
    if (out && row && offsets && horizontal && accumulator && taps <= SIZE_MAX / sizeof(float))
        weights = static_cast<float*>(tvg::malloc(taps * sizeof(float)));
    if (!out || !row || !offsets || !horizontal || !accumulator || !weights) {
        tvg::free(out); tvg::free(row); tvg::free(offsets); tvg::free(horizontal); tvg::free(accumulator); tvg::free(weights);
        jpgdDelete(decoder);
        error = 83;
        return nullptr;
    }
    std::memset(accumulator, 0, uint64_t(rw) * 8 * sizeof(float));
    temporaryPeak = overhead + uint64_t(srcW) * 4 + (uint64_t(rw) + 1) * sizeof(size_t) +
                    taps * sizeof(float) + uint64_t(rw) * 20 * sizeof(float);
    if (temporaryPeak > budget) {
        tvg::free(out); tvg::free(row); tvg::free(offsets); tvg::free(horizontal); tvg::free(accumulator); tvg::free(weights);
        jpgdDelete(decoder);
        error = ResultCode::Budget;
        return nullptr;
    }

    size_t tap = 0;
    for (unsigned jj = 0; jj < rw; ++jj) {
        auto j = uint64_t(rx) + jj;
        auto a = j * srcW, b = (j + 1) * srcW;
        auto first = a / gridW, end = (b + gridW - 1) / gridW;
        offsets[jj] = tap;
        for (auto i = first; i < end; ++i) {
            auto lo = std::max(a, i * uint64_t(gridW));
            auto hi = std::min(b, (i + 1) * uint64_t(gridW));
            weights[tap++] = static_cast<float>(static_cast<double>(hi - lo) / srcW);
        }
    }
    offsets[rw] = tap;

    unsigned nextOutput = ry;
    for (uint32_t y = 0; y < srcH; ++y) {
        if (jpgdDecodeScanline(decoder, row) != 0) { error = ResultCode::Corrupt; break; }
        auto firstK = std::max<uint64_t>(ry, uint64_t(y) * gridH / srcH);
        auto endK = std::min<uint64_t>(uint64_t(ry) + rh, (uint64_t(y + 1) * gridH + srcH - 1) / srcH);
        if (firstK < endK) {
            for (unsigned j = 0; j < rw; ++j) {
                float r = 0.0f, g = 0.0f, b = 0.0f;
                auto firstSample = uint64_t(rx + j) * srcW / gridW;
                for (auto t = offsets[j]; t < offsets[j + 1]; ++t, ++firstSample) {
                    auto px = row + firstSample * 4;
                    auto w = weights[t];
                    r += px[0] * w; g += px[1] * w; b += px[2] * w;
                }
                horizontal[j * 4 + 0] = r; horizontal[j * 4 + 1] = g;
                horizontal[j * 4 + 2] = b; horizontal[j * 4 + 3] = 255.0f;
            }
            for (auto k = firstK; k < endK; ++k) {
                auto lo = std::max(uint64_t(y) * gridH, k * srcH);
                auto hi = std::min(uint64_t(y + 1) * gridH, (k + 1) * srcH);
                auto w = static_cast<float>(static_cast<double>(hi - lo) / srcH);
                auto dst = accumulator + size_t(k & 1u) * rw * 4;
                for (unsigned c = 0; c < rw * 4; ++c) dst[c] += horizontal[c] * w;
            }
        }
        while (nextOutput < ry + rh) {
            auto last = (uint64_t(nextOutput + 1) * srcH - 1) / gridH;
            if (y != last) break;
            auto slot = accumulator + size_t(nextOutput & 1u) * rw * 4;
            auto rowOut = out + size_t(nextOutput - ry) * rw;
            for (unsigned x = 0; x < rw; ++x) {
                auto p = slot + x * 4;
                auto r = static_cast<unsigned>(std::min(255.0f, std::max(0.0f, p[0])) + 0.5f);
                auto g = static_cast<unsigned>(std::min(255.0f, std::max(0.0f, p[1])) + 0.5f);
                auto b = static_cast<unsigned>(std::min(255.0f, std::max(0.0f, p[2])) + 0.5f);
                rowOut[x] = (r & 255u) | ((g & 255u) << 8) | ((b & 255u) << 16) | 0xff000000u;
            }
            std::memset(slot, 0, size_t(rw) * 4 * sizeof(float));
            ++nextOutput;
        }
        if ((y & 63u) == 63u && cancelled && cancelled(context)) { error = ResultCode::Cancelled; break; }
    }
    if (!error && nextOutput != ry + rh) error = ResultCode::Corrupt;
    tvg::free(row); tvg::free(offsets); tvg::free(horizontal); tvg::free(accumulator); tvg::free(weights);
    jpgdDelete(decoder);
    if (error) { tvg::free(out); return nullptr; }
    return out;
}
#endif

} // namespace

struct LottieImageManager::Impl
{
    struct Resource
    {
        uint64_t hash1 = 0, hash2 = 0;
        uint32_t compressedSize = 0;
        float logicalW = 0, logicalH = 0;
        uint32_t srcW = 0, srcH = 0;
        uint32_t gridW = 0, gridH = 0;       // sampling density for the complete atlas
        uint32_t coverX0 = 0, coverY0 = 0, coverX1 = 0, coverY1 = 0; // union actually decoded
        uint32_t columns = 0, rows = 0;
        uint64_t bytes = 0;
        uint64_t lastUse = 0;
        tvg::Paint* paint = nullptr;          // one reference held by the cache
    };

    ImagePolicy policy;
    bool active = false;
    LottieComposition* comp = nullptr;
    float frame = 0;
    Matrix rootToPhysical = tvg::identity();
    uint64_t clock = 0;
    uint64_t totalResident = 0;
    ImageIssue blocking = ImageIssue::None;
    std::vector<Resource*> resources;
    std::vector<ImageReport> reportList;

    ~Impl()
    {
        clear();
    }

    void clear()
    {
        for (auto resource : resources) {
            totalResident -= resource->bytes;
            if (resource->paint) resource->paint->unref();
            delete resource;
        }
        resources.clear();
        totalResident = 0;
    }

    bool isEvictable(const Resource* resource) const
    {
        // The cache owns one reference. A scene currently using the paint
        // holds another; it must finish rendering before the texture can go.
        return resource->paint && resource->paint->refCnt() <= 1;
    }

    void record(LottieImage* image, int32_t layer, uint32_t requestedW, uint32_t requestedH,
                const Resource* resource, uint64_t temporaryPeak, ImageIssue issue)
    {
        ImageReport report;
        report.asset = image ? static_cast<uint32_t>(image->id) : 0;
        report.layer = layer;
        report.frame = frame;
        report.requestedWidth = requestedW;
        report.requestedHeight = requestedH;
        if (resource) {
            report.decodedWidth = resource->gridW;
            report.decodedHeight = resource->gridH;
            report.regionX = resource->coverX0;
            report.regionY = resource->coverY0;
            report.regionWidth = resource->coverX1 - resource->coverX0;
            report.regionHeight = resource->coverY1 - resource->coverY0;
            report.columns = resource->columns;
            report.rows = resource->rows;
            report.bytes = resource->bytes;
        }
        report.temporaryPeak = temporaryPeak;
        report.issue = issue;
        reportList.push_back(report);
        if (issue != ImageIssue::None && issue != ImageIssue::CacheHit && issue != ImageIssue::Degraded &&
            blocking == ImageIssue::None) blocking = issue;
    }

    static bool isCancelled(const void* context)
    {
        auto self = static_cast<const Impl*>(context);
        return self->comp && self->comp->cancelled && self->comp->cancelled->load(std::memory_order_relaxed);
    }

    static ImageIssue mapFailure(unsigned error)
    {
        if (error == LodePNGScaleResult::Cancelled) return ImageIssue::Cancelled;
        if (error == LodePNGScaleResult::Budget || error == 83) return ImageIssue::BudgetExceeded;
        if (error == LodePNGScaleResult::TooLarge) return ImageIssue::BudgetExceeded;
        if (error == LodePNGScaleResult::Unsupported) return ImageIssue::Unsupported;
        return ImageIssue::Corrupt;
    }

    void evictFor(uint64_t incoming, uint64_t limit)
    {
        if (totalResident + incoming <= limit) return;
        while (totalResident + incoming > limit) {
            Resource* victim = nullptr;
            for (auto resource : resources) {
                if (!isEvictable(resource)) continue;
                if (!victim || resource->lastUse < victim->lastUse) victim = resource;
            }
            if (!victim) return;
            auto itr = std::find(resources.begin(), resources.end(), victim);
            if (itr != resources.end()) resources.erase(itr);
            totalResident -= victim->bytes;
            if (victim->paint) victim->paint->unref();
            delete victim;
        }
    }

    void prune()
    {
        auto limit = std::min(policy.totalBudget, policy.deviceBudget);
        while (totalResident > limit) {
            Resource* victim = nullptr;
            for (auto resource : resources) {
                if (!isEvictable(resource)) continue;
                if (!victim || resource->lastUse < victim->lastUse) victim = resource;
            }
            if (!victim) break;
            auto itr = std::find(resources.begin(), resources.end(), victim);
            if (itr != resources.end()) resources.erase(itr);
            totalResident -= victim->bytes;
            if (victim->paint) victim->paint->unref();
            delete victim;
        }
    }

    Resource* find(uint64_t hash1, uint64_t hash2, uint32_t compressed, float logicalW, float logicalH,
                   uint32_t needW, uint32_t needH, double sourceX0, double sourceY0, double sourceX1, double sourceY1,
                   uint32_t srcW, uint32_t srcH)
    {
        Resource* best = nullptr;
        for (auto resource : resources) {
            if (resource->hash1 != hash1 || resource->hash2 != hash2 || resource->compressedSize != compressed ||
                resource->logicalW != logicalW || resource->logicalH != logicalH) continue;
            if (resource->gridW < needW || resource->gridH < needH) continue;
            // Convert the decoded coverage back to source pixel coordinates and
            // prove containment of the requested visible source region.
            const auto tolerance = 0.002;
            auto covX0 = double(resource->coverX0) * srcW / resource->gridW;
            auto covY0 = double(resource->coverY0) * srcH / resource->gridH;
            auto covX1 = double(resource->coverX1) * srcW / resource->gridW;
            auto covY1 = double(resource->coverY1) * srcH / resource->gridH;
            if (covX0 > sourceX0 + tolerance || covY0 > sourceY0 + tolerance ||
                covX1 < sourceX1 - tolerance || covY1 < sourceY1 - tolerance) continue;
            if (!best || resource->bytes < best->bytes) best = resource;
        }
        return best;
    }

};


LottieImageManager::LottieImageManager() : impl(new Impl) {}
LottieImageManager::~LottieImageManager() { delete impl; }


Result LottieImageManager::policy(const ImagePolicy& value)
{
    if (!value.enabled) {
        impl->clear();
        impl->policy = value;
        impl->active = false;
        impl->blocking = ImageIssue::None;
        impl->reportList.clear();
        return Result::Success;
    }
    if (value.width == 0 || value.height == 0 || value.width > INT32_MAX || value.height > INT32_MAX ||
        !value.imageBudget || !value.totalBudget || !value.deviceBudget || !value.temporaryBudget ||
        (value.quality != tvg::LottieAnimation::ImageQuality::Preview &&
         value.quality != tvg::LottieAnimation::ImageQuality::Exact) ||
        !finiteAffine(value.transform) || value.transform.e31 != 0.0f || value.transform.e32 != 0.0f || value.transform.e33 != 1.0f) {
        return Result::InvalidArguments;
    }
    if (value.visible.xMax || value.visible.yMax || value.visible.xMin || value.visible.yMin) {
        if (value.visible.xMin < 0 || value.visible.yMin < 0 || value.visible.xMax <= value.visible.xMin ||
            value.visible.yMax <= value.visible.yMin || value.visible.xMax > int32_t(value.width) ||
            value.visible.yMax > int32_t(value.height)) return Result::InvalidArguments;
    }
    // Density variants stay reusable across canvas/crop/budget changes.
    // A new device edge limit is the exception: already uploaded buckets may
    // exceed it, so they are rebuilt for the new device constraint.
    auto previousEdge = impl->policy.maxTextureSize ? impl->policy.maxTextureSize : 16384u;
    auto nextEdge = value.maxTextureSize ? value.maxTextureSize : 16384u;
    if (impl->active && previousEdge != nextEdge) impl->clear();
    impl->policy = value;
    impl->policy.maxTextureSize = nextEdge;
    impl->active = true;
    impl->prune();
    return Result::Success;
}


void LottieImageManager::prune()
{
    impl->prune();
}


bool LottieImageManager::enabled() const
{
    return impl->active;
}


void LottieImageManager::beginFrame(LottieComposition* comp, float frame)
{
    impl->comp = comp;
    impl->frame = frame;
    impl->blocking = ImageIssue::None;
    impl->reportList.clear();
    ++impl->clock;
    impl->rootToPhysical = tvg::identity();
    if (comp && comp->w > 0.0f && comp->h > 0.0f && std::isfinite(comp->w) && std::isfinite(comp->h)) {
        Matrix root{float(impl->policy.width) / comp->w, 0, 0, 0, float(impl->policy.height) / comp->h, 0, 0, 0, 1};
        // ThorVG products apply the right operand first. Canvas scale runs
        // first, followed by the caller's additional physical transform.
        impl->rootToPhysical = impl->policy.transform * root;
    }
}


Paint* LottieImageManager::acquire(LottieImage* image, int32_t layer, const Matrix& layerToRoot, bool cropSafe)
{
    if (!impl->active || !image) return nullptr;
    auto& asset = image->asset;
    if (!asset.data || !asset.size) {
        impl->record(image, layer, 0, 0, nullptr, 0, ImageIssue::Unsupported);
        return nullptr;
    }
    // The layer hierarchy maps to the root canvas first, then the root maps
    // to physical pixels (canvas scale followed by the optional transform).
    auto layerToPhysical = impl->rootToPhysical * layerToRoot;
    if (!finiteAffine(layerToRoot) || !finiteAffine(layerToPhysical)) {
        impl->record(image, layer, 0, 0, nullptr, 0, ImageIssue::Unsupported);
        return nullptr;
    }
    static const unsigned char signature[] = {137, 80, 78, 71, 13, 10, 26, 10};
    auto dataBytes = reinterpret_cast<const unsigned char*>(asset.data);
    bool jpeg = asset.size >= 3 && dataBytes[0] == 0xff && dataBytes[1] == 0xd8 && dataBytes[2] == 0xff;
    bool png = !jpeg && asset.size >= 33 && !std::memcmp(dataBytes, signature, sizeof(signature));
    uint32_t srcW = 0, srcH = 0;
    if (png) {
        srcW = (uint32_t(dataBytes[16]) << 24) | (uint32_t(dataBytes[17]) << 16) | (uint32_t(dataBytes[18]) << 8) | dataBytes[19];
        srcH = (uint32_t(dataBytes[20]) << 24) | (uint32_t(dataBytes[21]) << 16) | (uint32_t(dataBytes[22]) << 8) | dataBytes[23];
        if (!srcW || !srcH || srcW > INT32_MAX || srcH > INT32_MAX || dataBytes[28] != 0) {
            impl->record(image, layer, 0, 0, nullptr, 0, ImageIssue::Unsupported);
            return nullptr;
        }
    } else if (jpeg) {
#ifdef THORVG_JPG_LOADER_SUPPORT
        int w = 0, h = 0;
        auto decoder = jpgdHeader(asset.data, static_cast<int>(asset.size), &w, &h);
        if (!decoder || w <= 0 || h <= 0) {
            jpgdDelete(decoder);
            impl->record(image, layer, 0, 0, nullptr, 0, ImageIssue::Corrupt);
            return nullptr;
        }
        jpgdDelete(decoder);
        srcW = uint32_t(w); srcH = uint32_t(h);
#else
        impl->record(image, layer, 0, 0, nullptr, 0, ImageIssue::Unsupported);
        return nullptr;
#endif
    } else {
        impl->record(image, layer, 0, 0, nullptr, 0, ImageIssue::Unsupported);
        return nullptr;
    }
    auto logicalW = asset.width > 0.0f && std::isfinite(asset.width) ? asset.width : float(srcW);
    auto logicalH = asset.height > 0.0f && std::isfinite(asset.height) ? asset.height : float(srcH);

    // Normalize original pixels to the declared logical rectangle before the
    // layer/precomp/canvas transform. This also handles assets whose declared
    // Lottie size is not their encoded pixel size.
    Matrix sourceToLogical{logicalW / float(srcW), 0, 0, 0, logicalH / float(srcH), 0, 0, 0, 1};
    auto full = layerToPhysical * sourceToLogical;
    if (!finiteAffine(full)) {
        impl->record(image, layer, 0, 0, nullptr, 0, ImageIssue::Unsupported);
        return nullptr;
    }
    auto density = largestSingular(full);
    if (!std::isfinite(density)) {
        impl->record(image, layer, 0, 0, nullptr, 0, ImageIssue::Unsupported);
        return nullptr;
    }
    if (density <= 1e-9) return nullptr; // collapsed: zero-area coverage
    const auto wanted = std::min(1.0, density);
    uint32_t wantedW = static_cast<uint32_t>(std::min<double>(srcW, std::ceil(double(srcW) * wanted)));
    uint32_t wantedH = static_cast<uint32_t>(std::min<double>(srcH, std::ceil(double(srcH) * wanted)));
    if (!wantedW) wantedW = 1;
    if (!wantedH) wantedH = 1;

    // Physical support versus the policy crop. Conservative crops are enabled
    // only for layers the builder proved free of spatial effects/mattes.
    tvg::Point support[4] = {{0, 0}, {float(srcW), 0}, {float(srcW), float(srcH)}, {0, float(srcH)}};
    double bx0 = 1e300, by0 = 1e300, bx1 = -1e300, by1 = -1e300;
    for (auto& point : support) {
        auto p = point * full;
        bx0 = std::min<double>(bx0, p.x); bx1 = std::max<double>(bx1, p.x);
        by0 = std::min<double>(by0, p.y); by1 = std::max<double>(by1, p.y);
    }
    auto& visible = impl->policy.visible;
    double vx0 = visible.xMax ? visible.xMin : 0.0;
    double vy0 = visible.yMax ? visible.yMin : 0.0;
    double vx1 = visible.xMax ? visible.xMax : double(impl->policy.width);
    double vy1 = visible.yMax ? visible.yMax : double(impl->policy.height);
    auto ix0 = std::max(bx0, vx0), iy0 = std::max(by0, vy0);
    auto ix1 = std::min(bx1, vx1), iy1 = std::min(by1, vy1);
    if (ix0 >= ix1 || iy0 >= iy1) return nullptr; // fully outside output

    uint32_t rx0 = 0, ry0 = 0, rx1 = wantedW, ry1 = wantedH;
    if (cropSafe) {
        tvg::Matrix inverseMap;
        if (!tvg::inverse(&full, &inverseMap)) {
            impl->record(image, layer, wantedW, wantedH, nullptr, 0, ImageIssue::Unsupported);
            return nullptr;
        }
        tvg::Point physical[4] = {{float(ix0), float(iy0)}, {float(ix1), float(iy0)},
                                  {float(ix1), float(iy1)}, {float(ix0), float(iy1)}};
        double sx0 = 1e300, sy0 = 1e300, sx1 = -1e300, sy1 = -1e300;
        for (auto& point : physical) {
            auto p = point * inverseMap;
            sx0 = std::min<double>(sx0, p.x); sx1 = std::max<double>(sx1, p.x);
            sy0 = std::min<double>(sy0, p.y); sy1 = std::max<double>(sy1, p.y);
        }
        sx0 = std::max(0.0, sx0); sy0 = std::max(0.0, sy0);
        sx1 = std::min<double>(srcW, sx1); sy1 = std::min<double>(srcH, sy1);
        if (sx0 >= sx1 || sy0 >= sy1) return nullptr;
        // Outward rounding and one target texel of filtering overlap keep
        // bilinear samples at the crop edge backed by valid neighbours.
        rx0 = std::max<int64_t>(0, int64_t(std::floor(sx0 / srcW * wantedW)) - 1);
        ry0 = std::max<int64_t>(0, int64_t(std::floor(sy0 / srcH * wantedH)) - 1);
        rx1 = std::min<int64_t>(wantedW, int64_t(std::ceil(sx1 / srcW * wantedW)) + 1);
        ry1 = std::min<int64_t>(wantedH, int64_t(std::ceil(sy1 / srcH * wantedH)) + 1);
        if (rx0 >= rx1 || ry0 >= ry1) return nullptr;
    }

    hashBytes(image);
    const double requiredX0 = double(rx0) * srcW / wantedW;
    const double requiredY0 = double(ry0) * srcH / wantedH;
    const double requiredX1 = double(rx1) * srcW / wantedW;
    const double requiredY1 = double(ry1) * srcH / wantedH;
    if (auto hit = impl->find(image->assetHash1, image->assetHash2, asset.size, logicalW, logicalH,
                              wantedW, wantedH, requiredX0, requiredY0, requiredX1, requiredY1, srcW, srcH)) {
        hit->lastUse = ++impl->clock;
        impl->record(image, layer, wantedW, wantedH, hit, 0, ImageIssue::CacheHit);
        return hit->paint;
    }

    const auto maxEdge = impl->policy.maxTextureSize ? impl->policy.maxTextureSize : 16384u;
    const auto perImage = std::min({impl->policy.imageBudget, impl->policy.deviceBudget, impl->policy.totalBudget});
    const auto totalLimit = std::min(impl->policy.totalBudget, impl->policy.deviceBudget);
    std::vector<TileSpec> plan;
    if (!makePlan(wantedW, wantedH, rx0, ry0, rx1, ry1, maxEdge, plan)) {
        impl->record(image, layer, wantedW, wantedH, nullptr, 0, ImageIssue::DeviceLimit);
        return nullptr;
    }
    uint32_t actualW = wantedW, actualH = wantedH;
    uint32_t ax0 = rx0, ay0 = ry0, ax1 = rx1, ay1 = ry1;
    auto bytes = tileBytes(plan);
    auto fixed = uint64_t(0);
    for (auto resource : impl->resources) if (!impl->isEvictable(resource)) fixed += resource->bytes;
    auto capacity = totalLimit > fixed ? totalLimit - fixed : 0;
    auto allowed = std::min(perImage, capacity);
    bool degraded = false;

    if (bytes > allowed) {
        if (impl->policy.quality == tvg::LottieAnimation::ImageQuality::Exact) {
            impl->record(image, layer, wantedW, wantedH, nullptr, 0,
                         bytes > perImage ? ImageIssue::BudgetExceeded : ImageIssue::BudgetExceeded);
            return nullptr;
        }
        // Preview lowers the sampling density only as far as the budgets
        // require. A failed allocation never publishes a partial texture.
        while (bytes > allowed && (actualW > 1 || actualH > 1)) {
            auto ratio = std::sqrt(double(allowed) / double(bytes));
            if (!std::isfinite(ratio) || ratio >= 1.0) ratio = 0.98;
            ratio = std::max(0.05, ratio * 0.99);
            uint32_t nextW = actualW > 1 ? std::max<uint32_t>(1, uint32_t(std::floor(actualW * ratio))) : 1;
            uint32_t nextH = actualH > 1 ? std::max<uint32_t>(1, uint32_t(std::floor(actualH * ratio))) : 1;
            if (nextW == actualW && actualW > 1) --nextW;
            if (nextH == actualH && actualH > 1) --nextH;
            if (nextW == actualW && nextH == actualH) break;
            actualW = nextW; actualH = nextH;
            ax0 = std::max<int64_t>(0, int64_t(std::floor(double(rx0) * actualW / wantedW)));
            ay0 = std::max<int64_t>(0, int64_t(std::floor(double(ry0) * actualH / wantedH)));
            ax1 = std::min<int64_t>(actualW, int64_t(std::ceil(double(rx1) * actualW / wantedW)));
            ay1 = std::min<int64_t>(actualH, int64_t(std::ceil(double(ry1) * actualH / wantedH)));
            if (ax0 >= ax1) ax1 = std::min(actualW, ax0 + 1);
            if (ay0 >= ay1) ay1 = std::min(actualH, ay0 + 1);
            if (!makePlan(actualW, actualH, ax0, ay0, ax1, ay1, maxEdge, plan)) {
                impl->record(image, layer, wantedW, wantedH, nullptr, 0, ImageIssue::DeviceLimit);
                return nullptr;
            }
            bytes = tileBytes(plan);
        }
        if (bytes > allowed) {
            impl->record(image, layer, wantedW, wantedH, nullptr, 0, ImageIssue::BudgetExceeded);
            return nullptr;
        }
        degraded = actualW < wantedW || actualH < wantedH;
    }

    // The output buffers are now known to fit. Release only unreferenced LRU
    // entries before the decoder allocates its first output tile.
    impl->evictFor(bytes, totalLimit);
    if (impl->totalResident + bytes > totalLimit) {
        impl->record(image, layer, wantedW, wantedH, nullptr, 0, ImageIssue::BudgetExceeded);
        return nullptr;
    }

#if !defined(THORVG_PNG_LOADER_SUPPORT) && !defined(THORVG_JPG_LOADER_SUPPORT)
    impl->record(image, layer, wantedW, wantedH, nullptr, 0, ImageIssue::Unsupported);
    return nullptr;
#else
    std::vector<tvg::Picture*> decoded;
    decoded.reserve(plan.size());
    uint64_t peakTemporary = 0;
    ImageIssue failed = ImageIssue::None;
    auto makePicture = [&](uint32_t* pixels, const TileSpec& tile) -> tvg::Picture* {
        auto picture = tvg::Picture::gen();
        auto w = tile.x1 - tile.x0;
        auto h = tile.y1 - tile.y0;
        // Attach the owned buffer directly. Going through LoaderMgr's raw
        // pointer cache would serialize independent animation workers on its
        // global list and is unnecessary: each resource is already private.
        auto loader = new RawLoader;
        if (!loader->open(pixels, w, w, h, tvg::ColorSpace::ABGR8888, Ownership::Transfer)) {
            delete loader;
            tvg::free(pixels);
            picture->unref();
            return nullptr;
        }
        auto implPicture = tvg::to<tvg::PictureImpl>(picture);
        if (implPicture->load(loader) != Result::Success) {
            tvg::free(pixels);
            picture->unref();
            return nullptr;
        }
        implPicture->adaptive = true;
        auto logicalLeft = double(tile.x0) * logicalW / actualW;
        auto logicalTop = double(tile.y0) * logicalH / actualH;
        auto logicalRight = double(tile.x1) * logicalW / actualW;
        auto logicalBottom = double(tile.y1) * logicalH / actualH;
        picture->size(float(logicalRight - logicalLeft), float(logicalBottom - logicalTop));
        picture->translate(float(logicalLeft), float(logicalTop));
        return picture;
    };

    // Both decoders produce the same premultiplied RGBA8 samples. A single
    // decode covers the union of all tiles; only that bounded region is
    // staged, and every tile is then copied with its overlap and sampling
    // phase intact. One pass keeps cold latency independent of tile count.
    bool multiple = plan.size() > 1;
    uint32_t sx0 = actualW, sy0 = actualH, sx1 = 0, sy1 = 0;
    for (auto& tile : plan) {
        sx0 = std::min(sx0, tile.x0); sy0 = std::min(sy0, tile.y0);
        sx1 = std::max(sx1, tile.x1); sy1 = std::max(sy1, tile.y1);
    }
    auto stageW = sx1 - sx0, stageH = sy1 - sy0;
    auto stageBytes = uint64_t(stageW) * stageH * sizeof(uint32_t);
    if (multiple && stageBytes > impl->policy.temporaryBudget) {
        impl->record(image, layer, wantedW, wantedH, nullptr, 0, ImageIssue::BudgetExceeded);
        return nullptr;
    }
    auto decoderBudget = impl->policy.temporaryBudget - (multiple ? stageBytes : 0);
    uint32_t* staged = nullptr;
    unsigned decodeError = 0;
    uint64_t decoderPeak = 0;
    if (png) {
#ifdef THORVG_PNG_LOADER_SUPPORT
        LodePNGScaleRequest request = {};
        request.srcWidth = srcW; request.srcHeight = srcH;
        request.fullWidth = actualW; request.fullHeight = actualH;
        request.x = sx0; request.y = sy0; request.width = stageW; request.height = stageH;
        request.temporaryBudget = decoderBudget;
        request.context = impl;
        request.cancelled = &Impl::isCancelled;
        LodePNGScaleResult result = {};
        lodepng_scale_stream(asset.data, asset.size, request, result);
        staged = result.pixels; decodeError = result.error; decoderPeak = result.temporaryPeak;
#else
        decodeError = 0x80000003u;
#endif
    } else {
#ifdef THORVG_JPG_LOADER_SUPPORT
        staged = decodeJpegRegion(asset.data, asset.size, srcW, srcH, actualW, actualH,
                                  sx0, sy0, stageW, stageH, decoderBudget, &Impl::isCancelled, impl,
                                  decoderPeak, decodeError);
#else
        decodeError = 0x80000003u;
#endif
    }
    peakTemporary = decoderPeak + (multiple ? stageBytes : 0);
    if (decodeError) {
        failed = Impl::mapFailure(decodeError);
    } else if (!multiple) {
        if (auto picture = makePicture(staged, plan[0])) decoded.push_back(picture);
        else failed = ImageIssue::BudgetExceeded;
    } else if (staged) {
        for (auto& tile : plan) {
            auto w = tile.x1 - tile.x0;
            auto h = tile.y1 - tile.y0;
            auto bytesForTile = uint64_t(w) * h * sizeof(uint32_t);
            auto pixels = bytesForTile <= SIZE_MAX ? static_cast<uint32_t*>(tvg::malloc(static_cast<size_t>(bytesForTile))) : nullptr;
            if (!pixels) { failed = ImageIssue::BudgetExceeded; break; }
            for (uint32_t row = 0; row < h; ++row) {
                auto source = staged + (size_t(tile.y0 - sy0 + row) * stageW + (tile.x0 - sx0));
                std::memcpy(pixels + size_t(row) * w, source, size_t(w) * sizeof(uint32_t));
            }
            auto picture = makePicture(pixels, tile);
            if (!picture) { failed = ImageIssue::BudgetExceeded; break; }
            decoded.push_back(picture);
        }
        tvg::free(staged);
    } else failed = ImageIssue::BudgetExceeded;
    if (failed != ImageIssue::None) {
        for (auto picture : decoded) picture->unref();
        impl->record(image, layer, wantedW, wantedH, nullptr, peakTemporary, failed);
        return nullptr;
    }

    tvg::Paint* root = nullptr;
    if (decoded.size() == 1) {
        root = decoded[0];
        root->ref();
    } else {
        auto group = tvg::Scene::gen();
        for (size_t i = 0; i < decoded.size(); ++i) {
            auto holder = tvg::Scene::gen();
            auto clip = tvg::Shape::gen();
            auto left = double(plan[i].ownerX0) * logicalW / actualW;
            auto top = double(plan[i].ownerY0) * logicalH / actualH;
            auto right = double(plan[i].ownerX1) * logicalW / actualW;
            auto bottom = double(plan[i].ownerY1) * logicalH / actualH;
            clip->appendRect(float(left), float(top), float(right - left), float(bottom - top));
            holder->clip(clip);
            holder->add(decoded[i]);
            group->add(holder);
        }
        root = group;
        root->ref();
    }

    auto resource = new Impl::Resource;
    resource->hash1 = image->assetHash1; resource->hash2 = image->assetHash2;
    resource->compressedSize = asset.size;
    resource->logicalW = logicalW; resource->logicalH = logicalH;
    resource->srcW = srcW; resource->srcH = srcH;
    resource->gridW = actualW; resource->gridH = actualH;
    resource->coverX0 = actualW; resource->coverY0 = actualH;
    resource->coverX1 = resource->coverY1 = 0;
    for (auto& tile : plan) {
        resource->coverX0 = std::min(resource->coverX0, tile.x0);
        resource->coverY0 = std::min(resource->coverY0, tile.y0);
        resource->coverX1 = std::max(resource->coverX1, tile.x1);
        resource->coverY1 = std::max(resource->coverY1, tile.y1);
    }
    resource->columns = static_cast<uint32_t>(std::count_if(plan.begin(), plan.end(),
                                                            [&](auto& t) { return t.ownerY0 == plan[0].ownerY0; }));
    resource->rows = static_cast<uint32_t>(plan.size()) / resource->columns;
    resource->bytes = bytes;
    resource->lastUse = ++impl->clock;
    resource->paint = root;
    impl->resources.push_back(resource);
    impl->totalResident += bytes;
    impl->record(image, layer, wantedW, wantedH, resource, peakTemporary,
                 degraded ? ImageIssue::Degraded : ImageIssue::None);
    return root;
#endif
}


ImageIssue LottieImageManager::issue() const { return impl->blocking; }
Result LottieImageManager::result() const
{
    switch (impl->blocking) {
        case ImageIssue::None:
        case ImageIssue::CacheHit:
        case ImageIssue::Degraded: return Result::Success;
        case ImageIssue::Cancelled: return Result::InsufficientCondition;
        case ImageIssue::Unsupported: return Result::NonSupport;
        case ImageIssue::BudgetExceeded:
        case ImageIssue::DeviceLimit: return Result::FailedAllocation;
        default: return Result::SystemError;
    }
}
uint32_t LottieImageManager::reports() const { return static_cast<uint32_t>(impl->reportList.size()); }
bool LottieImageManager::report(uint32_t index, ImageReport& out) const
{
    if (index >= impl->reportList.size()) return false;
    out = impl->reportList[index];
    return true;
}
