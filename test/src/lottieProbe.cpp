#include <thorvg_lottie.h>
#include <fstream>
#include <iostream>
#include <memory>
#include <vector>
#include <thread>
#include <chrono>
using namespace tvg;
#ifdef DIAGNOSTICS
static int isolation()
{
    using Issue = LottieAnimation::Issue;
    LottieAnimation::Diagnostic d;
    auto read = [](const char* path) {
        std::ifstream file(path);
        return std::string(std::istreambuf_iterator<char>(file), {});
    };
    auto load = [](LottieAnimation* a, const std::string& data) {
        return a->picture()->load(data.data(), data.size(), "lot", nullptr, true) == Result::Success;
    };
    auto loop = read("budget.json"), good = read("leak.json"), bad = read("parse.json");
    std::unique_ptr<LottieAnimation> b(LottieAnimation::gen());
    if (!load(b.get(), bad) || !b->diagnostic(0, d) || d.code != Issue::ParseFailure) return 10;
    if (!load(b.get(), good) || b->diagnostic(0, d)) return 11;
    for (int i = 0; i < 12; ++i) {
        std::unique_ptr<LottieAnimation> a(LottieAnimation::gen());
        if (!load(a.get(), loop) || a->diagnostic(0, d)) return 12;
        if (a->frame(5) != Result::Success) return 13;
        std::thread cancel([&] {
            auto start = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - start < std::chrono::microseconds(100)) std::this_thread::yield();
            a->cancelExpressions();
        });
        auto ok = b->frame(i % 2 ? 1 : 7) == Result::Success && !b->diagnostic(0, d);
        cancel.join();
        if (!ok || !a->diagnostic(0, d) || d.code != Issue::Cancelled || d.frame != 5) {
            printf("iteration=%d ok=%d code=%d frame=%f\n", i, int(ok), int(d.code), d.frame);
            return 14;
        }
        if (a->frame(2) != Result::Success || a->diagnostic(0, d)) return 15;
        if (a->frame(5) != Result::Success) return 16;
        a->cancelExpressions();
        a.reset();
        if (b->diagnostic(0, d)) return 17;
    }
    return 0;
}
#endif

int main(int argc, char** argv)
{
    if (Initializer::init(2) != Result::Success) return 1;
    if (argc < 2) return 7;
#ifdef DIAGNOSTICS
    if (std::string(argv[1]) == "--isolation") {
        int result = isolation();
        Initializer::term();
        return result;
    }
#endif
    int status = 0;
    {
        std::ifstream file(argv[1], std::ios::binary);
        std::string data((std::istreambuf_iterator<char>(file)), {});
        std::unique_ptr<LottieAnimation> a(LottieAnimation::gen());
        std::unique_ptr<SwCanvas> canvas(SwCanvas::gen());
        std::vector<uint32_t> pixels(64 * 64);
        auto p = a->picture();
        if (p->load(data.data(), data.size(), "lot", nullptr, true) != Result::Success) return 2;
        p->size(64, 64);
        if (canvas->target(pixels.data(), 64, 64, 64, ColorSpace::ABGR8888) != Result::Success) return 3;
        if (canvas->add(p) != Result::Success) return 4;
        for (int i = 2; i < argc; ++i) {
            float frame = std::stof(argv[i]);
            if (frame != a->curFrame() && a->frame(frame) != Result::Success) return 5;
            if (canvas->update() != Result::Success || canvas->draw(true) != Result::Success || canvas->sync() != Result::Success) status = 6;
            unsigned hash = 2166136261u, count = 0;
            for (auto x : pixels) {
                hash = (hash ^ x) * 16777619u;
                count += x != 0;
            }
            printf("%.2f %08x %u %08x %08x", frame, hash, count, pixels[8*64+8], pixels[8*64+40]);
#ifdef DIAGNOSTICS
            LottieAnimation::Diagnostic d;
            for (unsigned j = 0; a->diagnostic(j, d); ++j)
                printf(" %d/%d/%d/%d/%.2f", int(d.code), d.layer, d.index, d.type, d.frame);
#endif
            puts("");
            fflush(stdout);
        }
    }
    Initializer::term();
    return status;
}
