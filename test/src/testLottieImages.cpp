/*
 * Copyright (c) 2026 ThorVG project. All rights reserved.
 * SPDX-License-Identifier: MIT
 */

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <thorvg_lottie.h>

#ifdef TVG_TEST_WGL
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
    #include <GL/gl.h>
#endif

using namespace tvg;
using Anim = LottieAnimation;
using Policy = Anim::ImagePolicy;
using Report = Anim::ImageReport;
using Issue = Anim::ImageIssue;
using Pixels = std::vector<uint32_t>;

namespace {

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "FAILED %s:%d %s\n", __FILE__, __LINE__, #expr); std::exit(1); } } while (0)
#define OK(expr) CHECK((expr) == Result::Success)

std::string readFile(const std::string& path)
{
    std::ifstream file(path, std::ios::binary);
    CHECK(file.good());
    return {std::istreambuf_iterator<char>(file), {}};
}

std::string sample(const char* name)
{
    return readFile(std::string(TEST_DIR) + "/adaptive/" + name + ".json");
}

std::string replace(std::string json, const char* key, const char* value)
{
    auto at = json.find(key);
    CHECK(at != std::string::npos);
    return json.replace(at, std::string(key).size(), value);
}

#ifdef TVG_TEST_WGL
#define GLFUNC(name, args) reinterpret_cast<void(APIENTRY*)args>(wglGetProcAddress(#name))

struct Context
{
    HWND window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    HDC dc = GetDC(window);
    HGLRC gl;

    Context()
    {
        PIXELFORMATDESCRIPTOR format = {};
        format.nSize = sizeof(format);
        format.nVersion = 1;
        format.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
        format.iPixelType = PFD_TYPE_RGBA;
        format.cColorBits = 32;
        format.cAlphaBits = 8;
        CHECK(SetPixelFormat(dc, ChoosePixelFormat(dc, &format), &format));
        gl = wglCreateContext(dc);
        CHECK(gl && wglMakeCurrent(dc, gl));
        CHECK(wglGetProcAddress("glGenFramebuffers"));
        int size = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &size);
        std::printf("WGL %s maxTextureSize=%d\n", glGetString(GL_RENDERER), size);
    }

    ~Context()
    {
        if (gl && wglGetCurrentContext() == gl) CHECK(wglMakeCurrent(nullptr, nullptr));
        if (gl) CHECK(wglDeleteContext(gl));
        if (dc) ReleaseDC(window, dc);
        if (window) DestroyWindow(window);
    }
};
Context* current = nullptr;
#endif

Policy policy(unsigned w = 1600, unsigned h = 880)
{
    Policy p;
    p.width = w;
    p.height = h;
    p.imageBudget = 128ull << 20;
    return p;
}

struct Player
{
    Policy p;
    bool gpu;
    Pixels pixels;
    std::unique_ptr<Anim> anim{Anim::gen()};
    std::unique_ptr<Canvas> canvas;
#ifdef TVG_TEST_WGL
    GLuint tex = 0, fbo = 0;
#endif

    Player(const std::string& data, Policy config, bool gl = false) : p(config), gpu(gl)
    {
        OK(anim->imagePolicy(p));
        OK(anim->picture()->load(data.data(), uint32_t(data.size()), "lot", nullptr, true));
        target();
        OK(canvas->add(anim->picture()));
    }

    void target()
    {
        auto w = p.width, h = p.height;
        pixels.resize(size_t(w) * h);
        OK(anim->picture()->size(float(w), float(h)));
        if (!gpu) {
            if (!canvas) canvas.reset(SwCanvas::gen());
            OK(static_cast<SwCanvas*>(canvas.get())->target(pixels.data(), w, w, h, ColorSpace::ABGR8888));
            return;
        }
#ifdef TVG_TEST_WGL
        CHECK(current);
        if (!tex) glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        if (!fbo) GLFUNC(glGenFramebuffers, (GLsizei, GLuint*))(1, &fbo);
        GLFUNC(glBindFramebuffer, (GLenum, GLuint))(0x8D40, fbo);
        GLFUNC(glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))(0x8D40, 0x8CE0, GL_TEXTURE_2D, tex, 0);
        auto status = reinterpret_cast<GLenum(APIENTRY*)(GLenum)>(wglGetProcAddress("glCheckFramebufferStatus"));
        CHECK(status && status(0x8D40) == 0x8CD5);
        if (!canvas) canvas.reset(GlCanvas::gen());
        OK(static_cast<GlCanvas*>(canvas.get())->target(nullptr, current->dc, current->gl, fbo, w, h, ColorSpace::ABGR8888S));
#else
        CHECK(false);
#endif
    }

    void update(Policy next)
    {
        OK(anim->imagePolicy(next));
        auto resize = p.width != next.width || p.height != next.height;
        p = next;
        if (resize) target();
    }

    const Pixels& draw(int frame = 0, Result expected = Result::Success)
    {
        if (frame != int(anim->curFrame())) OK(anim->frame(float(frame)));
        OK(canvas->update());
        OK(canvas->draw(true));
        OK(canvas->sync());
        auto result = anim->imageResult();
        if (result != expected) std::printf("frame=%d result=%d expected=%d reports=%u\n", frame, int(result), int(expected), anim->imageReports());
        CHECK(result == expected);
        Report r;
        CHECK(!anim->imageReport(anim->imageReports(), r));
#ifdef TVG_TEST_WGL
        if (gpu) {
            GLFUNC(glBindFramebuffer, (GLenum, GLuint))(0x8D40, fbo);
            glReadPixels(0, 0, p.width, p.height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
            CHECK(glGetError() == GL_NO_ERROR);
            for (unsigned y = 0; y < p.height / 2; ++y) {
                auto row = pixels.begin() + size_t(y) * p.width;
                std::swap_ranges(row, row + p.width, pixels.end() - size_t(y + 1) * p.width);
            }
        }
#endif
        return pixels;
    }

    Report report(unsigned i = 0) const
    {
        Report r;
        CHECK(anim->imageReport(i, r));
        CHECK(r.regionX + r.regionWidth <= r.decodedWidth);
        CHECK(r.regionY + r.regionHeight <= r.decodedHeight);
        return r;
    }

    ~Player()
    {
        canvas.reset();
        anim.reset();
#ifdef TVG_TEST_WGL
        if (tex) {
            glDeleteTextures(1, &tex);
            GLFUNC(glDeleteFramebuffers, (GLsizei, const GLuint*))(1, &fbo);
            CHECK(glGetError() == GL_NO_ERROR);
        }
#endif
    }
};

void equalPixels(const Pixels& a, const Pixels& b, unsigned w, Region region = {})
{
    CHECK(a.size() == b.size());
    if (!region.xMax) region = {0, 0, int(w), int(a.size() / w)};
    for (auto y = region.yMin; y < region.yMax; ++y) {
        for (auto x = region.xMin; x < region.xMax; ++x) {
            auto i = y * w + x;
            if (a[i] == b[i]) continue;
            std::fprintf(stderr, "pixel (%d,%d) %08x != %08x\n", x, y, a[i], b[i]);
            CHECK(false);
        }
    }
}

void order(bool gl)
{
    auto data = sample("order6");
    auto p = policy(200, 100);
    Player cold(data, p, gl);
    auto expected = cold.draw(2);
    CHECK(cold.report().decodedWidth == 100);
    for (unsigned y = 0; y < 100; ++y) {
        for (unsigned x = 0; x < 200; ++x) {
            auto c = expected[y * 200 + x];
            if (y < 50 && x >= 50 && x < 150) CHECK(c == 0xff808080 || c == 0xff7f7f7f);
            else CHECK(!c);
        }
    }
    for (auto budget : {80000u, 160000u}) {
        p.totalBudget = budget;
        Player play(data, p, gl);
        for (int frame : {0, 1, 2, 2, 0, 2, 1, 2}) {
            play.draw(frame);
            auto r = play.report();
            CHECK(r.layer == 1 && r.frame == frame);
            CHECK(r.requestedWidth == r.decodedWidth && r.requestedHeight == r.decodedHeight);
            if (frame == 2) equalPixels(expected, play.pixels, 200);
        }
        if (budget == 160000) CHECK(play.report().issue == Issue::CacheHit);
    }
}

void limits(bool gl)
{
    auto data = sample("edge6-0");
    auto p = policy();
    Player player(data, p, gl);
    auto full = player.draw();
    CHECK(full[40 * p.width + 150] == 0xffffffff);
    auto peak = player.report().temporaryPeak;
    CHECK(peak);
    for (auto field : {&Policy::imageBudget, &Policy::totalBudget, &Policy::deviceBudget}) {
        for (auto budget : {80000, 79999, 80001, 40000, 80000}) {
            auto next = p;
            next.*field = budget;
            player.update(next);
            auto fail = budget < 80000;
            player.draw(0, fail ? Result::FailedAllocation : Result::Success);
            auto r = player.report();
            if (fail) CHECK(r.issue == Issue::BudgetExceeded && !r.bytes);
            else {
                CHECK(r.bytes == 80000);
                equalPixels(full, player.pixels, p.width);
            }
        }
    }
    p.temporaryBudget = 1;
    player.update(p);
    player.draw();
    CHECK(player.report().issue == Issue::CacheHit && !player.report().temporaryPeak);
    p.temporaryBudget = peak;
    p.visible = {800, 600, 900, 700};
    player.update(p);
    player.draw();
    CHECK(!player.anim->imageReports() && !player.pixels[40 * p.width + 150]);
    p.visible = {};
    player.update(p);
    equalPixels(full, player.draw(), p.width);
    CHECK(player.anim->imageReports() == 1);
    auto invalid = p;
    invalid.transform.e12 = NAN;
    CHECK(player.anim->imagePolicy(invalid) == Result::InvalidArguments);
    invalid = p;
    invalid.visible = {0, 0, 0, 20};
    CHECK(player.anim->imagePolicy(invalid) == Result::InvalidArguments);
    equalPixels(full, player.draw(), p.width);
    p.quality = Anim::ImageQuality::Preview;
    p.imageBudget = 40000;
    player.update(p);
    player.draw();
    CHECK(player.report().issue == Issue::Degraded && player.report().bytes <= 40000);
    p.quality = Anim::ImageQuality::Exact;
    player.update(p);
    player.draw(0, Result::FailedAllocation);
    p.imageBudget = 80000;
    player.update(p);
    equalPixels(full, player.draw(), p.width);
    for (unsigned edge : {1, 2}) {
        p.maxTextureSize = edge;
        player.update(p);
        player.draw(0, Result::FailedAllocation);
        CHECK(player.report().issue == Issue::DeviceLimit);
    }
    p = policy();
    p.maxTextureSize = 64;
    Player tiled(data, p, gl);
    equalPixels(full, tiled.draw(), p.width);
    auto r = tiled.report();
    CHECK(r.bytes == 206 * 102 * 4 && r.columns == 4 && r.rows == 2);
    for (int delta : {-1, 0, 1}) {
        p.temporaryBudget = r.temporaryPeak + delta;
        Player temp(data, p, gl);
        temp.draw(0, delta < 0 ? Result::FailedAllocation : Result::Success);
        p.temporaryBudget = r.temporaryPeak;
        p.imageBudget = r.bytes + delta;
        tiled.update(p);
        tiled.draw(0, delta < 0 ? Result::FailedAllocation : Result::Success);
        p.imageBudget = r.bytes;
    }
}

void geometry(bool gl)
{
    auto p = policy();
    auto data = sample("edge6-0");
    for (auto scale : {"[55, 55]", "[55.001, 55.001]"}) {
        Player img(replace(data, "[100, 100]", scale), p, gl);
        img.draw();
        CHECK(img.report().decodedWidth == (std::string(scale) == "[55, 55]" ? 110 : 111));
    }
    for (auto name : {"edge6-0", "edge6-1", "edge6-2", "edge6-3", "half6", "rotate6"}) {
        Player img(sample(name), p, gl);
        auto ref = img.draw();
        CHECK(std::count_if(ref.begin(), ref.end(), [](uint32_t v) { return v >> 24; }) > 10000);
        if (std::string(name) == "edge6-1") {
            CHECK(std::abs(int(ref[40 * p.width + 99] & 255) - 26) <= 1);
            CHECK(std::abs(int(ref[40 * p.width + 100] & 255) - 229) <= 1);
        }
        for (unsigned edge : {63, 64, 65, 512, 0}) {
            auto next = p;
            next.maxTextureSize = edge;
            Player split(sample(name), next, gl);
            equalPixels(ref, split.draw(), p.width);
            auto r = split.report();
            CHECK((r.columns * r.rows > 1) == (edge >= 63 && edge <= 65));
        }
    }
    for (int quarter = -3; quarter <= 3; ++quarter) {
        auto x = 300.0f + quarter * 0.25f;
        auto pos = std::string("\"p\": {\"k\": [") + std::to_string(x) + ", 0]}";
        auto shifted = replace(data, "\"p\": {\"k\": [100, 0]}", pos.c_str());
        for (auto scale : {99.9f, 100.0f, 100.1f, 125.0f}) {
            auto size = std::string("[") + std::to_string(scale) + ", 80]";
            Player img(replace(shifted, "[100, 100]", size.c_str()), p, gl);
            auto& pixels = img.draw();
            for (int col : {299, 300}) {
                float weight = (col + 0.5f - x) * (100.0f / scale) + 0.5f;
                auto expected = int(std::round(std::min(1.0f, std::max(0.0f, weight)) * 255));
                CHECK(std::abs(int(pixels[40 * p.width + col] & 255) - expected) <= 1);
            }
            if (scale == 100 && quarter > 0) {
                auto a = int(pixels[40 * p.width + 200] >> 24);
                CHECK(std::abs(a - (255 - 64 * quarter)) <= 1);
            }
        }
    }
    auto blur = sample("blur6");
    Player effect(blur, p, gl);
    auto ref = effect.draw();
    CHECK(ref[85 * p.width + 220] >> 24);
    for (Region crop : {Region{220, 85, 234, 100}, {6, 85, 20, 100}, {20, 36, 220, 50}, {20, 150, 220, 164},
                        {6, 36, 20, 50}, {220, 36, 234, 50}, {6, 150, 20, 164}, {220, 150, 234, 164}}) {
        p.visible = crop;
        p.maxTextureSize = 64;
        effect.update(p);
        equalPixels(ref, effect.draw(), p.width, crop);
        CHECK(effect.anim->imageReports() == 1);
    }
    p.visible = {800, 600, 900, 700};
    effect.update(p);
    effect.draw();
    CHECK(effect.anim->imageReports() == 0);
}

#ifdef TVG_TEST_WGL
void contexts(Context& first)
{
    Context second;
    auto bind = [](Context& c) {
        current = &c;
        CHECK(wglMakeCurrent(c.dc, c.gl));
    };
    bind(first);
    auto p = policy();
    p.maxTextureSize = 64;
    Player a(sample("blur6"), p, true);
    auto expected = a.draw();
    CHECK(expected[85 * p.width + 220] >> 24);
    for (int i = 0; i < 6; ++i) {
        bind(i % 2 ? first : second);
        Player target(sample("edge6-0"), p, true);
        auto canvas = static_cast<GlCanvas*>(a.canvas.get());
        OK(canvas->target(nullptr, current->dc, current->gl, target.fbo, p.width, p.height, ColorSpace::ABGR8888S));
        auto original = a.fbo;
        a.fbo = target.fbo;
        equalPixels(expected, a.draw(), p.width);
        a.fbo = original;
    }
}
#endif

void instances()
{
    auto json = sample("edge6-0");
    auto begin = json.find("{\"ty\": 2");
    auto end = json.rfind("]}");
    CHECK(begin != std::string::npos && end != std::string::npos);
    auto second = replace(json.substr(begin, end - begin), "\"ind\": 1", "\"ind\": 2");
    second = replace(second, "\"p\": {\"k\": [100, 0]}", "\"p\": {\"k\": [300, 0]}");
    json.insert(end, "," + second);
    for (bool enabled : {false, true}) {
        auto p = policy();
        p.enabled = enabled;
        p.totalBudget = 80000;
        Player a(json, p);
        auto& pixels = a.draw();
        CHECK(pixels[150] == 0xffffffff && pixels[350] == 0xffffffff);
        if (enabled) {
            CHECK(a.anim->imageReports() == 2);
            CHECK(a.report(1).issue == Issue::CacheHit);
        }
    }
}

void invalidInputs()
{
    auto p = policy();
    for (auto name : {"crc", "trunc", "badpal", "badmime", "empty", "missing", "webp", "external", "apng", "interlace"}) {
        auto unsupported = std::string(name) == "webp" || std::string(name) == "external" ||
                           std::string(name) == "apng" || std::string(name) == "interlace";
        Player a(sample(name), policy(65, 37));
        a.draw(0, unsupported ? Result::NonSupport : Result::SystemError);
        CHECK(a.report().issue == (unsupported ? Issue::Unsupported : Issue::Corrupt));
        CHECK(!a.report().bytes);
    }
    Player a(sample("edge6-0"), p);
    auto full = a.draw();
    p.transform.e11 = p.transform.e22 = 0.5f;
    a.update(p);
    a.draw();
    CHECK(a.report().decodedWidth == 100);
    p.transform.e12 = -1.0f;
    a.update(p);
    a.draw();
    CHECK(a.report().decodedWidth == 200);
    p.transform.e11 = 0;
    a.update(p);
    a.draw();
    CHECK(!a.anim->imageReports());
    a.update(policy());
    equalPixels(full, a.draw(), p.width);

    Player slot(sample("slot"), policy(65, 37));
    auto original = slot.draw();
    auto id = slot.anim->gen(sample("slot2").c_str());
    CHECK(id && !slot.anim->gen(sample("slotbad").c_str()));
    OK(slot.anim->apply(id));
    CHECK(slot.draw() != original);
    OK(slot.anim->apply(0));
    equalPixels(original, slot.draw(), 65);
    OK(slot.anim->del(id));

    auto json = sample("order6");
    auto copy = json;
    std::unique_ptr<Anim> borrow(Anim::gen());
    OK(borrow->imagePolicy(policy(200, 100)));
    OK(borrow->picture()->load(json.data(), uint32_t(json.size()), "lot", nullptr, false));
    CHECK(borrow->imageResult() == Result::Success);
    CHECK(json == copy);
}

void repeatedPolicy(bool gl)
{
    auto data = sample("order6");
    auto p = policy(200, 100);
    Player a(data, p, gl);
    auto ref = a.draw(2);
    CHECK(ref[50] >> 24);
    for (unsigned j = 0; j < 100; ++j) {
        p.maxTextureSize = j % 2 ? 0 : 16384;
        a.update(p);
        equalPixels(ref, a.draw(2), p.width);
        auto r = a.report();
        CHECK(r.frame == 2 && r.issue == Issue::CacheHit && !r.temporaryPeak && r.bytes == 20000);
    }

    auto smaller = p;
    smaller.transform.e11 = smaller.transform.e22 = 0.5f;
    a.update(smaller);
    a.update(smaller);  // a pending change must survive a repeated assignment
    a.draw(2);
    CHECK(a.report().decodedWidth == 50);
    auto invalid = smaller;
    invalid.transform.e33 = 0.99999994f;
    CHECK(a.anim->imagePolicy(invalid) == Result::InvalidArguments);
    a.update(p);
    equalPixels(ref, a.draw(2), p.width);
    a.update(p);
    equalPixels(Player(data, p, gl).draw(1), a.draw(1), p.width);

    auto slots = policy(65, 37);
    Player slot(sample("slot"), slots, gl);
    auto original = slot.draw();
    auto id = slot.anim->gen(sample("slot2").c_str());
    CHECK(id);
    OK(slot.anim->apply(id));
    slot.update(slots);
    auto changed = slot.draw();
    CHECK(changed != original);
    slot.update(slots);
    equalPixels(changed, slot.draw(), slots.width);
    OK(slot.anim->apply(0));
    slot.update(slots);
    equalPixels(original, slot.draw(), slots.width);
    OK(slot.anim->del(id));
}

void snapshots(bool gl)
{
    auto data = sample("order6");
    auto p = policy(200, 100);
    p.totalBudget = 80000;
    for (bool reverse : {false, true}) {
        Player copies(data, p, gl);
        OK(copies.canvas->remove());
        Pixels ref;
        Paint* keep = nullptr;
        {
            Player owner(data, p, gl);
            ref = owner.draw(2);
            auto first = owner.anim->picture()->duplicate();
            CHECK(first);
            auto second = first->duplicate();
            CHECK(second);
            keep = reverse ? first : second;
            OK(copies.canvas->add(first));
            OK(copies.canvas->add(second));
            equalPixels(ref, copies.draw(), p.width);
            OK(copies.canvas->remove(reverse ? second : first));
            equalPixels(ref, copies.draw(), p.width);
            owner.draw(1, Result::FailedAllocation);
            CHECK(owner.report().issue == Issue::BudgetExceeded);
            equalPixels(ref, copies.draw(), p.width);
        }
        equalPixels(ref, copies.draw(), p.width);
        OK(copies.canvas->remove(keep));
    }

    Player owner(data, p, gl);
    owner.draw(2);
    Player copies(data, p, gl);
    OK(copies.canvas->remove());
    OK(copies.canvas->add(owner.anim->picture()->duplicate()));
    copies.draw();
    owner.draw(1, Result::FailedAllocation);
    OK(copies.canvas->remove());
    owner.update(p);  // the last external consumer is gone, retry unchanged limits
    equalPixels(Player(data, p, gl).draw(1), owner.draw(1), p.width);
}

#ifdef TVG_TEST_WGL
void programVariants()
{
    Player a(sample("order6"), policy(200, 100), true);
    OK(a.canvas->remove());
    Fill::ColorStop stops[] = {{0.0f, 255, 0, 0, 255}, {1.0f, 0, 0, 255, 255}};
    for (unsigned i = 0; i < 4; ++i) {
        auto shape = Shape::gen();
        OK(shape->appendRect(0, 0, 200, 100));
        if (i == 0) OK(shape->fill(255, 255, 255));
        else {
            Fill* gradient = nullptr;
            if (i == 1) {
                auto g = LinearGradient::gen();
                OK(g->linear(0, 0, 200, 0));
                gradient = g;
            } else if (i == 2) {
                auto g = RadialGradient::gen();
                OK(g->radial(100, 50, 100, 100, 50, 0));
                gradient = g;
            } else {
                auto g = ConicGradient::gen();
                OK(g->conic(100, 50));
                gradient = g;
            }
            OK(gradient->colorStops(stops, 2));
            OK(shape->fill(gradient));
        }
        OK(a.canvas->add(shape));
        auto ref = a.draw();
        CHECK(ref[50 * 200 + 25] >> 24);
        if (i) CHECK(ref[50 * 200 + 25] != ref[50 * 200 + 100]);
        equalPixels(ref, a.draw(), 200);
        OK(a.canvas->remove());
    }
    for (unsigned i = 1; i <= unsigned(MaskMethod::Darken); ++i) {
        auto shape = Shape::gen();
        OK(shape->appendRect(0, 0, 200, 100));
        OK(shape->fill(255, 0, 0, 180));
        auto mask = Shape::gen();
        OK(mask->appendCircle(80, 50, 40, 40));
        OK(mask->fill(255, 255, 255, 120));
        OK(shape->mask(mask, MaskMethod(i)));
        OK(a.canvas->add(shape));
        auto ref = a.draw();
        CHECK(std::any_of(ref.begin(), ref.end(), [](uint32_t pixel) { return pixel >> 24; }));
        equalPixels(ref, a.draw(), 200);
        OK(a.canvas->remove());
    }
}

void lostContext(Context& original)
{
    for (unsigned phase = 0; phase < 3; ++phase) {
        auto p2 = policy(200, 100);
        Player survivor(sample("order6"), p2, true);
        auto ref = survivor.draw(2);
        Context other;
        current = &other;
        auto p = policy();
        p.maxTextureSize = 64;
        {
            Player a(sample("blur6"), p, true);
            a.draw();
            if (phase) {
                OK(a.canvas->update());
                OK(a.canvas->draw(true));
                if (phase == 2) OK(a.canvas->sync());
            }
            CHECK(wglMakeCurrent(nullptr, nullptr));
            CHECK(wglDeleteContext(other.gl));
            other.gl = nullptr;
            if (phase == 2) {
                CHECK(ReleaseDC(other.window, other.dc));
                CHECK(DestroyWindow(other.window));
                other.dc = nullptr;
                other.window = nullptr;
            }
            a.tex = a.fbo = 0;  // GL retired both along with the old context
            CHECK(wglMakeCurrent(original.dc, original.gl));
            current = &original;
            if (phase == 1) CHECK(a.canvas->sync() != Result::Success);
            else CHECK(a.canvas->update() == Result::InsufficientCondition);
        }
        CHECK(wglMakeCurrent(original.dc, original.gl));
        CHECK(glGetError() == GL_NO_ERROR);
        equalPixels(ref, survivor.draw(2), p2.width);
        Player fresh(sample("blur6"), p, true);
        CHECK(fresh.draw()[85 * p.width + 220] >> 24);
    }
}
#endif

void stress(unsigned count)
{
    auto data = sample("order6");
    auto p = policy(200, 100);
    auto expected = Player(data, p).draw(2);
    std::vector<std::thread> workers;
    for (unsigned i = 0; i < count; ++i) {
        workers.emplace_back([&]() {
            for (unsigned j = 0; j < 100; ++j) {
                Player a(data, p);
                a.draw(1);
                equalPixels(expected, a.draw(2), p.width);
                OK(a.anim->frame(0));
            }
        });
    }
    for (auto& t : workers) t.join();
}

} // namespace

int main(int argc, char** argv)
{
    unsigned threads = argc > 1 ? std::atoi(argv[1]) : 2;
    OK(Initializer::init(threads));
    std::printf("ThorVG %s threads=%u\n", Initializer::version(nullptr, nullptr, nullptr), threads);
    order(false);
    limits(false);
    geometry(false);
    instances();
    repeatedPolicy(false);
    snapshots(false);
    invalidInputs();
    stress(2);
    stress(4);
    std::puts("SW policy, sampling, tiles, effects and 2/4 x 100 independent players passed");
#ifdef TVG_TEST_WGL
    {
        Context context;
        current = &context;
        order(true);
        limits(true);
        geometry(true);
        contexts(context);
        repeatedPolicy(true);
        snapshots(true);
        programVariants();
        lostContext(context);
        std::puts("WGL passed");
    }
#endif
    OK(Initializer::term());
    return 0;
}
