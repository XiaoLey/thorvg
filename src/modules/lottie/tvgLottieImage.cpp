/*
 * Copyright (c) 2026 ThorVG project. All rights reserved.
 * SPDX-License-Identifier: MIT
 */

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <new>
#include <vector>

#include "tvgMath.h"
#include "tvgPicture.h"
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

struct TilePlan
{
    uint32_t columns, rows, stepX, stepY;
    uint64_t bytes;

    bool setup(uint32_t w, uint32_t h, uint32_t edge)
    {
        // Never enumerate a potentially enormous grid just to find its cost.
        if (edge < 3 && (w > edge || h > edge)) return false;
        stepX = w <= edge ? w : edge - 2;
        stepY = h <= edge ? h : edge - 2;
        columns = 1 + (w - 1) / stepX;
        rows = 1 + (h - 1) / stepY;
        auto paddedW = w + 2ull * (columns - 1);
        auto paddedH = h + 2ull * (rows - 1);
        if (paddedH > UINT64_MAX / 4 / paddedW) return false;
        bytes = paddedW * paddedH * 4;
        return true;
    }
};

// One contiguous output region is the final CPU backing store. Upload strided
// subviews directly, including one shared texel on either side of each seam.
struct GridLoader : RawLoader
{
    RenderImageGrid grid;

    bool init(const TilePlan& plan, uint32_t gridW, uint32_t gridH, uint32_t x0, uint32_t y0,
              const std::atomic<bool>* cancelled)
    {
        grid.w = gridW;
        grid.h = gridH;
        grid.x = x0;
        grid.y = y0;
        grid.count = plan.columns * plan.rows;
        grid.tiles = new (std::nothrow) RenderImageTile[grid.count];
        if (!grid.tiles) return false;
        auto tile = grid.tiles;
        for (uint32_t y = 0; y < surface.h; y += plan.stepY) {
            auto bottom = std::min(y + plan.stepY, surface.h);
            for (uint32_t x = 0; x < surface.w; x += plan.stepX, ++tile) {
                if (((tile - grid.tiles) & 255) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) return false;
                auto right = std::min(x + plan.stepX, surface.w);
                tile->owner = {int32_t(x0 + x), int32_t(y0 + y), int32_t(x0 + right), int32_t(y0 + bottom)};
                auto left = x ? x - 1 : x;
                auto top = y ? y - 1 : y;
                tile->x = x0 + left;
                tile->y = y0 + top;
                tile->surface.setup(surface.buf32 + size_t(top) * surface.stride + left, surface.stride,
                                    right - left + (right < surface.w), bottom - top + (bottom < surface.h),
                                    surface.channelSize, surface.cs);
            }
        }
        surface.grid = &grid;
        return true;
    }
};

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

// The transform is stored in floats. Snap only an integer whose exact
// ratio rounds back to the same float (e.g. 110/200 at 55%).
uint32_t gridSize(uint32_t size, double density)
{
    auto value = size * density;
    auto lower = std::floor(value);
    if (lower >= 1 && density == double(float(lower / size))) return uint32_t(lower);
    return std::max(1u, uint32_t(std::ceil(value)));
}

// Bound only static kernels here. Never evaluate a property twice to
// estimate the bounds of a dynamic or cross-composition effect.
bool effectSupport(LottieLayer* layer, double scale, double& extent)
{
    extent = 1.0;  // rasterization and kernel rounding
    for (auto fx : layer->effects) {
        if (!fx->enable) continue;
        LottieFloat* blur = nullptr;
        if (fx->type == LottieEffect::GaussianBlur) {
            blur = &static_cast<LottieFxGaussianBlur*>(fx)->blurness;
        } else if (fx->type == LottieEffect::DropShadow) {
            auto shadow = static_cast<LottieFxDropShadow*>(fx);
            if (shadow->distance.frames || shadow->distance.exp) return false;
            extent += std::ceil(std::abs(shadow->distance.value) * scale);
            blur = &shadow->blurness;
        } else if (fx->type == LottieEffect::Custom) {
            auto effect = static_cast<LottieFxCustom*>(fx);
            if (effect->kind() != LottieFxCustom::Kind::BoxBlur) return false;
            auto radius = effect->propertyAtIndex(1);
            auto iterations = effect->propertyAtIndex(2);
            if (!radius || !iterations || !radius->property || !iterations->property ||
                radius->property->type != LottieProperty::Type::Float ||
                iterations->property->type != LottieProperty::Type::Float) return false;
            auto r = static_cast<LottieFloat*>(radius->property);
            auto n = static_cast<LottieFloat*>(iterations->property);
            if (r->frames || r->exp || n->frames || n->exp) return false;
            extent += std::ceil(std::abs(r->value) * scale) * std::ceil(tvg::clamp(n->value, 1.0f, 50.0f));
            continue;
        } else return false;
        if (blur->frames || blur->exp) return false;
        // SW uses at most three box passes. GL extends by two sigmas.
        auto sigma = 0.3 * std::abs(blur->value) * scale;
        extent += 3 * (std::ceil(sigma) + 1);
    }
    return std::isfinite(extent);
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
    // Preflight the coefficients before begin_decoding() can allocate them.
    // The baseline reserve covers decoder tables, MCU rows and block slack.
    auto overhead = (uint64_t(1) << 20) + uint64_t(srcW) * 64 + jpgdCoefficientBytes(decoder);
    size_t taps = 0;
    for (unsigned jj = 0; jj < rw; ++jj) {
        auto j = uint64_t(rx) + jj;
        taps += size_t(((j + 1) * srcW + gridW - 1) / gridW - j * srcW / gridW);
    }
    temporaryPeak = overhead + uint64_t(srcW) * 4 + (uint64_t(rw) + 1) * sizeof(size_t) +
                    taps * sizeof(float) + uint64_t(rw) * 12 * sizeof(float);
    if (temporaryPeak > budget || temporaryPeak > SIZE_MAX) {
        jpgdDelete(decoder);
        error = ResultCode::Budget;
        return nullptr;
    }
    if (jpgdBeginDecoding(decoder) != 0) {
        jpgdDelete(decoder);
        error = ResultCode::Corrupt;
        return nullptr;
    }

    auto out = static_cast<uint32_t*>(tvg::malloc(uint64_t(rw) * rh * sizeof(uint32_t)));
    auto row = static_cast<uint8_t*>(tvg::malloc(uint64_t(srcW) * 4));
    auto offsets = static_cast<size_t*>(tvg::malloc((uint64_t(rw) + 1) * sizeof(size_t)));
    auto horizontal = static_cast<float*>(tvg::malloc(uint64_t(rw) * 4 * sizeof(float)));
    auto accumulator = static_cast<float*>(tvg::malloc(uint64_t(rw) * 8 * sizeof(float)));
    auto weights = tvg::malloc<float>(taps * sizeof(float));
    if (!out || !row || !offsets || !horizontal || !accumulator || !weights) {
        tvg::free(out); tvg::free(row); tvg::free(offsets); tvg::free(horizontal); tvg::free(accumulator); tvg::free(weights);
        jpgdDelete(decoder);
        error = 83;
        return nullptr;
    }
    std::memset(accumulator, 0, uint64_t(rw) * 8 * sizeof(float));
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
        uint32_t maxEdge;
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
        return resource->paint->refCnt() == 1 && to<PictureImpl>(resource->paint)->loader->sharing == 0;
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
        // Shared row decoder errors. Lottie can be built without either codec.
        if (error == 0x80000002u) return ImageIssue::Cancelled;
        if (error == 0x80000004u || error == 83 || error == 0x80000001u) return ImageIssue::BudgetExceeded;
        if (error == 0x80000003u) return ImageIssue::Unsupported;
        return ImageIssue::Corrupt;
    }

    void evictFor(uint64_t incoming, uint64_t limit)
    {
        if (incoming > limit) return;
        while (totalResident > limit - incoming) {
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
        evictFor(0, std::min(policy.totalBudget, policy.deviceBudget));
    }

    Resource* find(uint64_t hash1, uint64_t hash2, uint32_t compressed, float logicalW, float logicalH,
                   uint32_t needW, uint32_t needH, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
    {
        // Reuse incurs no additional charge. Pinned resources still count
        // after a policy reduction, including those held by another layer.
        if (totalResident > std::min(policy.totalBudget, policy.deviceBudget)) return nullptr;
        Resource* best = nullptr;
        for (auto resource : resources) {
            if (resource->bytes > policy.imageBudget || resource->maxEdge > policy.maxTextureSize) continue;
            if (resource->hash1 != hash1 || resource->hash2 != hash2 || resource->compressedSize != compressed ||
                resource->logicalW != logicalW || resource->logicalH != logicalH) continue;
            // Extra texels belong to the filter, not to the drawable region.
            // A different grid also changes the area filter, even at higher density.
            if (resource->gridW != needW || resource->gridH != needH) continue;
            if (resource->coverX0 > x0 || resource->coverY0 > y0 ||
                resource->coverX1 < x1 || resource->coverY1 < y1) continue;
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
    // Keep compatible variants, even when a new device changes the edge limit.
    impl->policy = value;
    if (!impl->policy.maxTextureSize) impl->policy.maxTextureSize = 16384;
    impl->active = true;
    impl->prune();
    return Result::Success;
}


// Re-evaluate a successful, image-only frame from its live scene. It still
// pins every referenced grid. A failed or degraded request must be retried:
// releasing an external duplicate may have made space since the last draw.
bool LottieImageManager::repeat(const ImagePolicy& request)
{
    if (!impl->active || !request.enabled || !impl->comp || impl->reportList.empty() ||
        impl->blocking != ImageIssue::None) return false;
    const auto& policy = impl->policy;
    if (policy.width != request.width || policy.height != request.height || policy.quality != request.quality ||
        policy.imageBudget != request.imageBudget || policy.totalBudget != request.totalBudget ||
        policy.deviceBudget != request.deviceBudget || policy.temporaryBudget != request.temporaryBudget ||
        policy.maxTextureSize != (request.maxTextureSize ? request.maxTextureSize : 16384)) return false;
    const auto& a = policy.visible;
    const auto& b = request.visible;
    if (a.xMin != b.xMin || a.xMax != b.xMax || a.yMin != b.yMin || a.yMax != b.yMax) return false;
    const auto& x = policy.transform;
    const auto& y = request.transform;
    if (x.e11 != y.e11 || x.e12 != y.e12 || x.e13 != y.e13 || x.e21 != y.e21 || x.e22 != y.e22 ||
        x.e23 != y.e23 || x.e31 != y.e31 || x.e32 != y.e32 || x.e33 != y.e33) return false;

    for (auto child : impl->comp->root->children) {
        auto layer = static_cast<LottieLayer*>(child);
        if (layer->type != LottieLayer::Image || !layer->effects.empty() || !layer->masks.empty() ||
            layer->matteTarget || layer->matteSrc) return false;
    }
    for (const auto& report : impl->reportList) {
        if (report.issue != ImageIssue::None && report.issue != ImageIssue::CacheHit) return false;
    }
    for (auto& report : impl->reportList) {
        report.issue = ImageIssue::CacheHit;
        report.temporaryPeak = 0;
    }
    return true;
}


void LottieImageManager::missing(uint32_t asset, int32_t layer)
{
    impl->record(nullptr, layer, 0, 0, nullptr, 0, ImageIssue::Corrupt);
    impl->reportList.back().asset = asset;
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


Paint* LottieImageManager::acquire(LottieImage* image, LottieLayer* node, const Matrix& layerToRoot, bool isolated)
{
    if (!impl->active || !image) return nullptr;
    auto layer = node->ix;
    if (Impl::isCancelled(impl)) {
        impl->record(image, layer, 0, 0, nullptr, 0, ImageIssue::Cancelled);
        return nullptr;
    }
    auto cropSafe = isolated && node->effects.empty();
    auto& asset = image->asset;
    if (!asset.data || !asset.size) {
        impl->record(image, layer, 0, 0, nullptr, 0, asset.path && !asset.mimeType ? ImageIssue::Unsupported : ImageIssue::Corrupt);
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
    auto declaresPng = asset.mimeType && !strcasecmp(asset.mimeType, "png");
    auto declaresJpeg = asset.mimeType && (!strcasecmp(asset.mimeType, "jpeg") || !strcasecmp(asset.mimeType, "jpg"));
    if (declaresPng != png || declaresJpeg != jpeg || (jpeg && asset.size > INT32_MAX)) {
        impl->record(image, layer, 0, 0, nullptr, 0, ImageIssue::Corrupt);
        return nullptr;
    }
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
        if (!image->assetHashed) {
            // jpgd synthesizes an EOI at end of stream. Reject a truncated
            // attachment before doing so can silently yield a partial frame.
            auto end = asset.size;
            while (end > 2 && !(dataBytes[end - 2] == 0xff && dataBytes[end - 1] == 0xd9)) --end;
            int w = 0, h = 0;
            auto decoder = end > 2 ? jpgdHeader(asset.data, int(asset.size), &w, &h) : nullptr;
            jpgdDelete(decoder);
            if (w <= 0 || h <= 0) {
                impl->record(image, layer, 0, 0, nullptr, 0, ImageIssue::Corrupt);
                return nullptr;
            }
            image->jpegWidth = uint32_t(w);
            image->jpegHeight = uint32_t(h);
        }
        srcW = image->jpegWidth;
        srcH = image->jpegHeight;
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
    auto det = double(full.e11) * full.e22 - double(full.e12) * full.e21;
    if (!density || !det) return nullptr; // zero area
    const auto wanted = std::min(1.0, density);
    auto wantedW = gridSize(srcW, wanted);
    auto wantedH = gridSize(srcH, wanted);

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
    // Effects can contribute even if their input lies entirely outside the
    // target. Only reject an empty intersection for a proven local layer.
    if (isolated && (ix0 >= ix1 || iy0 >= iy1)) {
        if (cropSafe) return nullptr;
        double extent;
        if (tvg::identity(static_cast<const Matrix*>(&impl->policy.transform)) && effectSupport(node, largestSingular(layerToPhysical), extent) &&
            (bx1 + extent <= vx0 || by1 + extent <= vy0 || bx0 - extent >= vx1 || by0 - extent >= vy1)) return nullptr;
    }

    uint32_t rx0 = 0, ry0 = 0, rx1 = wantedW, ry1 = wantedH;
    if (cropSafe) {
        // Invert the affine part in double precision. The float inverse
        // need not round its homogeneous component to exactly one.
        double sx0 = srcW, sy0 = srcH, sx1 = 0, sy1 = 0;
        for (auto x : {ix0 - full.e13, ix1 - full.e13}) {
            for (auto y : {iy0 - full.e23, iy1 - full.e23}) {
                auto u = (full.e22 * x - full.e12 * y) / det;
                auto v = (full.e11 * y - full.e21 * x) / det;
                sx0 = std::min(sx0, u); sx1 = std::max(sx1, u);
                sy0 = std::min(sy0, v); sy1 = std::max(sy1, v);
            }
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

    impl->prune();
    hashBytes(image);
    if (auto hit = impl->find(image->assetHash1, image->assetHash2, asset.size, logicalW, logicalH,
                              wantedW, wantedH, rx0, ry0, rx1, ry1)) {
        hit->lastUse = ++impl->clock;
        impl->record(image, layer, wantedW, wantedH, hit, 0, ImageIssue::CacheHit);
        return hit->paint;
    }

    const auto maxEdge = impl->policy.maxTextureSize ? impl->policy.maxTextureSize : 16384u;
    const auto perImage = std::min({impl->policy.imageBudget, impl->policy.deviceBudget, impl->policy.totalBudget});
    const auto totalLimit = std::min(impl->policy.totalBudget, impl->policy.deviceBudget);
    TilePlan plan;
    if (!plan.setup(rx1 - rx0, ry1 - ry0, maxEdge)) {
        impl->record(image, layer, wantedW, wantedH, nullptr, 0, ImageIssue::DeviceLimit);
        return nullptr;
    }
    uint32_t actualW = wantedW, actualH = wantedH;
    uint32_t ax0 = rx0, ay0 = ry0, ax1 = rx1, ay1 = ry1;
    auto& bytes = plan.bytes;
    auto fixed = uint64_t(0);
    for (auto resource : impl->resources) if (!impl->isEvictable(resource)) fixed += resource->bytes;
    auto capacity = totalLimit > fixed ? totalLimit - fixed : 0;
    auto allowed = std::min(perImage, capacity);
    bool degraded = false;

    if (bytes > allowed) {
        if (impl->policy.quality == tvg::LottieAnimation::ImageQuality::Exact) {
            impl->record(image, layer, wantedW, wantedH, nullptr, 0,
                         ImageIssue::BudgetExceeded);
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
            if (!plan.setup(ax1 - ax0, ay1 - ay0, maxEdge)) {
                impl->record(image, layer, wantedW, wantedH, nullptr, 0, ImageIssue::DeviceLimit);
                return nullptr;
            }
        }
        if (bytes > allowed) {
            impl->record(image, layer, wantedW, wantedH, nullptr, 0, ImageIssue::BudgetExceeded);
            return nullptr;
        }
        degraded = actualW < wantedW || actualH < wantedH;
    }

    if (degraded) {
        if (auto hit = impl->find(image->assetHash1, image->assetHash2, asset.size, logicalW, logicalH,
                                  actualW, actualH, ax0, ay0, ax1, ay1)) {
            hit->lastUse = ++impl->clock;
            impl->record(image, layer, wantedW, wantedH, hit, 0, ImageIssue::Degraded);
            return hit->paint;
        }
    }

    // Bound descriptor and draw-task growth independently of RGBA bytes.
    if (uint64_t(plan.columns) * plan.rows > 65536 || bytes > SIZE_MAX) {
        impl->record(image, layer, wantedW, wantedH, nullptr, 0, ImageIssue::DeviceLimit);
        return nullptr;
    }

    // The output buffers are now known to fit. Release only unreferenced LRU
    // entries before the decoder allocates its first output tile.
    impl->evictFor(bytes, totalLimit);
    if (impl->totalResident > totalLimit - bytes) {
        impl->record(image, layer, wantedW, wantedH, nullptr, 0, ImageIssue::BudgetExceeded);
        return nullptr;
    }

#if !defined(THORVG_PNG_LOADER_SUPPORT) && !defined(THORVG_JPG_LOADER_SUPPORT)
    impl->record(image, layer, wantedW, wantedH, nullptr, 0, ImageIssue::Unsupported);
    return nullptr;
#else
    auto sx0 = ax0, sy0 = ay0;
    auto stageW = ax1 - ax0, stageH = ay1 - ay0;
    auto decoderBudget = impl->policy.temporaryBudget;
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
    if (decodeError || !staged || Impl::isCancelled(impl)) {
        auto issue = decodeError ? Impl::mapFailure(decodeError) : (staged ? ImageIssue::Cancelled : ImageIssue::BudgetExceeded);
        tvg::free(staged);
        impl->record(image, layer, wantedW, wantedH, nullptr, decoderPeak, issue);
        return nullptr;
    }

    auto loader = new GridLoader;
    loader->open(staged, stageW, stageW, stageH, ColorSpace::ABGR8888, Ownership::Transfer);
    auto cancelled = impl->comp ? impl->comp->cancelled : nullptr;
    if (!loader->init(plan, actualW, actualH, ax0, ay0, cancelled) || Impl::isCancelled(impl)) {
        auto issue = Impl::isCancelled(impl) ? ImageIssue::Cancelled : ImageIssue::BudgetExceeded;
        delete loader;
        impl->record(image, layer, wantedW, wantedH, nullptr, decoderPeak, issue);
        return nullptr;
    }
    auto root = tvg::Picture::gen();
    root->ref();
    if (to<PictureImpl>(root)->load(loader) != Result::Success) {
        root->unref();
        impl->record(image, layer, wantedW, wantedH, nullptr, decoderPeak, ImageIssue::BudgetExceeded);
        return nullptr;
    }
    root->size(logicalW, logicalH);

    auto resource = new Impl::Resource;
    resource->hash1 = image->assetHash1; resource->hash2 = image->assetHash2;
    resource->compressedSize = asset.size;
    resource->logicalW = logicalW; resource->logicalH = logicalH;
    resource->srcW = srcW; resource->srcH = srcH;
    resource->gridW = actualW; resource->gridH = actualH;
    resource->coverX0 = ax0; resource->coverY0 = ay0;
    resource->coverX1 = ax1; resource->coverY1 = ay1;
    resource->columns = plan.columns;
    resource->rows = plan.rows;
    resource->maxEdge = std::max(std::min(stageW, maxEdge), std::min(stageH, maxEdge));
    resource->bytes = bytes;
    resource->lastUse = ++impl->clock;
    resource->paint = root;
    impl->resources.push_back(resource);
    impl->totalResident += bytes;
    impl->record(image, layer, wantedW, wantedH, resource, decoderPeak,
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
