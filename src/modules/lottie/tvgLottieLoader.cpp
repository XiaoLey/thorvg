/*
 * Copyright (c) 2023 - 2026 ThorVG project. All rights reserved.

 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:

 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.

 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "tvgStr.h"
 #include "tvgLottieLoader.h"
#include "tvgLottieModel.h"
#include "tvgLottieParser.h"
#include "tvgLottieBuilder.h"
#include "tvgCompressor.h"

/************************************************************************/
/* Internal Class Implementation                                        */
/************************************************************************/

LottieCustomSlot::~LottieCustomSlot()
{
    for (auto& p : props) {
        delete (p.prop);
    }
}


bool LottieLoader::prepare()
{
    LottieParser parser(content, dirName, builder.expressions());
    if (!parser.parse()) return false;
    comp = parser.comp;
    comp->staticColorFallback = colorFallback;
    comp->staticColorUsed = false;
    comp->cancelled = &cancelled;
    if (parser.slots) {
        auto slotcode = gen(parser.slots, true);
        apply(slotcode, true);
        del(slotcode, true);
        tvg::free(parser.slots);
        parser.slots = nullptr;
    }
    builder.build(comp);
    release();
    return true;
}


void LottieLoader::run(unsigned tid)
{
    if (comp) builder.update(comp, frameNo);      // update frame
    else if (prepare()) builder.update(comp, 0);  // initial loading
    cancelled.store(false);
    build = false;
}


bool LottieLoader::diagnostic(uint32_t index, tvg::LottieAnimation::Diagnostic& out)
{
    sync();
    if (!comp) {
        if (index) return false;
        out = {tvg::LottieAnimation::Issue::ParseFailure, -1, -1, -1, frameNo, 0};
        return true;
    }
    if (index >= comp->issueCount) return false;
    out = comp->issues[index];
    return true;
}


void LottieLoader::release()
{
    if (owner != Ownership::Borrow) {
        tvg::free((char*)content);
        content = nullptr;
    }
}


/************************************************************************/
/* External Class Implementation                                        */
/************************************************************************/

LottieLoader::LottieLoader() :
    AnimLoader(FileType::Lot)
{
    builder.images = &images;
}


LottieLoader::~LottieLoader()
{
    done();

    release();

    //TODO: correct position?
    delete(comp);

    tvg::free(dirName);
}

Result LottieLoader::header()
{
    //A single thread doesn't need to perform intensive tasks.
    if (TaskScheduler::threads() == 0) {
        Loader::read();
        if (prepare()) {
            w = static_cast<float>(comp->w);
            h = static_cast<float>(comp->h);
            segmentEnd = frameCnt = comp->frameCnt();
            frameRate = comp->frameRate;
            return Result::Success;
        }
        return Result::InvalidArguments;
    }

    //Quickly validate the given Lottie file without parsing in order to get the animation info.
    auto startFrame = 0.0f;
    auto endFrame = 0.0f;
    uint32_t depth = 0;

    auto p = content;

    while (*p != '\0') {
        if (*p == '{') {
            ++depth;
            ++p;
            continue;
        }
        if (*p == '}') {
            --depth;
            ++p;
            continue;
        }
        if (*p != '"') {
            ++p;
            continue;
        }
        auto key = ++p;
        while (*p != '\0' && *p != '"') {
            if (*p == '\\' && *(p + 1) != '\0') ++p;
            ++p;
        }
        if (*p == '\0') break;
        auto len = p - key;
        ++p;
        if (depth != 1) continue;

        auto v = p;
        while (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r')
            ++v;
        if (*v != ':') continue;
        ++v;

        float* field = nullptr;
        if (len == 2 && !strncmp(key, "fr", 2)) field = &frameRate;
        else if (len == 2 && !strncmp(key, "ip", 2)) field = &startFrame;
        else if (len == 2 && !strncmp(key, "op", 2)) field = &endFrame;
        else if (len == 1 && *key == 'w') field = &w;
        else if (len == 1 && *key == 'h') field = &h;
        if (!field) continue;

        char* e;
        *field = toFloat(v, &e);
        p = e;
    }

    if (depth != 0) return Result::InvalidArguments;

    if (!std::isfinite(frameRate) || !std::isfinite(startFrame) || !std::isfinite(endFrame) ||
        !std::isfinite(w) || !std::isfinite(h) || w <= 0 || h <= 0 || frameRate < FLOAT_EPSILON) {
        TVGLOG("LOTTIE", "Not a Lottie file? Frame rate is 0!");
        return Result::InvalidArguments;
    }

    segmentEnd = frameCnt = (endFrame - startFrame);

    TVGLOG("LOTTIE", "info: frame rate = %f, duration = %f size = %f x %f", frameRate, frameCnt / frameRate, w, h);

    return Result::Success;
}

Result LottieLoader::open(const char* data, uint32_t size, const LoaderOps& _ops)
{
    auto ops = static_cast<const PictureOps*>(&_ops);
    if (ops->caller != tvg::Type::Picture) return Result::InvalidArguments;

    if (!data || !size || size_t(size) == SIZE_MAX) return Result::InvalidArguments;
    // Parsing is in situ and requires a trailing NUL. A borrowed span may be
    // read-only, shared with other loaders or end exactly at a page boundary.
    owner = ops->owner;
    if (owner == Ownership::Copy || owner == Ownership::Borrow) {
        auto buffer = tvg::malloc<char>(size_t(size) + 1);
        if (!buffer) return Result::FailedAllocation;
        memcpy(buffer, data, size);
        buffer[size] = '\0';
        content = buffer;
        owner = Ownership::Copy;
    } else content = data;
    this->size = size;
    dirName = ops->rpath ? duplicate(ops->rpath) : duplicate(".");
    builder.resolver = ops->resolver;
    if (ops->policy) {
        auto result = images.policy(*static_cast<const tvg::LottieAnimation::ImagePolicy*>(ops->policy));
        if (result != Result::Success) return result;
    }

    return header();
}

Result LottieLoader::open(const char* path, const LoaderOps& ops)
{
#ifdef THORVG_FILE_IO_SUPPORT
    if (ops.caller != tvg::Type::Picture) return Result::InvalidArguments;

    if ((content = Loader::open(path, size, true))) {
        dirName = tvg::dirname(path);
        owner = Ownership::Transfer;
        builder.resolver = static_cast<const PictureOps*>(&ops)->resolver;
        if (auto policy = static_cast<const PictureOps*>(&ops)->policy) {
            auto result = images.policy(*static_cast<const tvg::LottieAnimation::ImagePolicy*>(policy));
            if (result != Result::Success) return result;
        }
        return header();
    }
    return Result::InvalidArguments;
#else
    return Result::NonSupport;
#endif
}


bool LottieLoader::resize(Paint* paint, float w, float h)
{
    if (!paint) return false;

    auto sx = w / this->w;
    auto sy = h / this->h;
    Matrix m = {sx, 0, 0, 0, sy, 0, 0, 0, 1};
    paint->transform(m);

    //apply the scale to the base clipper
    auto clipper = PAINT(paint)->clipper;
    if (clipper) clipper->transform(m);

    return true;
}


bool LottieLoader::read()
{
    // the loading has been already completed
    if (!Loader::read()) return true;

    if (!content || size == 0) return false;

    TaskScheduler::request(this);

    return true;
}


Paint* LottieLoader::paint()
{
    sync();

    if (!comp) return nullptr;
    comp->initiated = true;
    return comp->root->scene;
}


bool LottieLoader::apply(uint32_t slotcode, bool byDefault)
{
    if ((!byDefault && !ready()) || !comp || comp->slots.empty()) return false;
    if (curSlot == slotcode) return true;

    auto applied = false;

    // Reset all slots if slotcode is 0
    if (slotcode == 0) {
        for (auto& p : comp->slots) p->reset();
        applied = true;
    } else {
        //Find the custom slot with the slotcode
        INLIST_FOREACH(this->slots, slot) {
            if (slot->code != slotcode) continue;
            //apply the custom slot property to the targets.
            for (auto& p : slot->props) {
                p.target->apply(p.prop, byDefault);
            }
            applied = true;
            break;
        }
    }
    if (applied) {
        curSlot = slotcode;
        build = true;
    }
    return applied;
}


bool LottieLoader::del(uint32_t slotcode, bool byDefault)
{
    if (!slotcode || (!byDefault && !ready()) || !comp || comp->slots.empty()) return false;

    // Search matching value and remove
    INLIST_SAFE_FOREACH(this->slots, slot) {
        if (slot->code != slotcode) continue;
        if (!byDefault) {
            for (auto& p : slot->props) {
                p.target->reset();
            }
            build = true;
        }
        this->slots.remove(slot);
        delete(slot);
        if (curSlot == slotcode) curSlot = 0;
        break;
    }
    return true;
}


uint32_t LottieLoader::gen(const char* slots, bool byDefault)
{
    if (!slots || (!byDefault && !ready()) || !comp || comp->slots.empty()) return 0;

    //parsing slot json
    auto temp = byDefault ? slots : duplicate(slots);
    LottieParser parser(temp, dirName, builder.expressions());
    parser.comp = comp;
    
    auto idx = 0;
    auto custom = new LottieCustomSlot(djb2Encode(slots));

    //Generates list of the custom slot overriding
    while (auto sid = djb2Encode(parser.sid(idx == 0))) {
        //Associates the overrding target to apply for the current custom slot
        auto found = false;
        for (auto& p : comp->slots) {
            if (p->sid != sid) continue;  // find target
            if (auto prop = parser.parse(p)) custom->props.push({prop, p});
            found = true;
            break;
        }

        if (!found) parser.skip(); //skip the value if the target slot is not found
        ++idx;
    }

    if (!byDefault) tvg::free((char*)temp);

    //Success, valid custom slot.
    if (custom->props.count > 0) {
        this->slots.back(custom);
        return custom->code;
    }

    delete(custom);
    return 0;
}


float LottieLoader::shorten(float frameNo)
{
    //This ensures that the target frame number is reached.
    return nearbyintf((frameNo + startFrame()) * 10000.0f) * 0.0001f;
}


bool LottieLoader::frame(float no)
{
    no = shorten(no);

    //Skip update if frame diff is too small.
    if (!builder.tween.active && fabsf(this->frameNo - no) <= 0.0009f) return false;

    this->done();

    cancelled.store(false);
    this->frameNo = no;

    builder.tween.off();

    if (comp) comp->clear();     //clear synchronously

    TaskScheduler::request(this);

    return true;
}


float LottieLoader::startFrame()
{
    return segmentBegin;
}

float LottieLoader::curFrame()
{
    return frameNo - startFrame();
}


float LottieLoader::duration()
{
    return (segmentEnd - segmentBegin) / frameRate;
}

bool LottieLoader::sync()
{
    done();

    if (build) {
        if (comp) comp->clear();
        run(0);
    }
    return true;
}


uint32_t LottieLoader::markersCnt()
{
    return ready() ? comp->markers.count : 0;
}

const char* LottieLoader::markers(uint32_t index, float* begin, float* end)
{
    if (!ready() || index >= comp->markers.count) return nullptr;
    auto marker = comp->markers[index];
    if (begin) *begin = marker->time;
    if (end) *end = marker->time + marker->duration;
    return marker->name;
}

Result LottieLoader::segment(float begin, float end)
{
    if (begin < 0.0f) begin = 0.0f;
    if (end > frameCnt) end = frameCnt;

    if (begin > end) return Result::InvalidArguments;

    segmentBegin = begin;
    segmentEnd = end;

    return Result::Success;
}


bool LottieLoader::segment(const char* marker, float& begin, float& end)
{
    if (!ready() || comp->markers.count == 0) return false;

    for (auto& p : comp->markers) {
        if (!strcmp(marker, p->name)) {
            begin = p->time;
            end = p->time + p->duration;
            return true;
        }
    }
    return false;
}


bool LottieLoader::ready()
{
    // The composition pointer is installed before default slots and the
    // hierarchy have finished building. Only the worker may use it early.
    done();
    return comp != nullptr;
}

bool LottieLoader::tweenTo(float to)
{
    done();

    builder.tween.on(shorten(to));

    return true;
}

bool LottieLoader::tween(float progress)
{
    if (!builder.tween.active || builder.tween.legacy) return false;

    // Skip update if frame diff is too small.
    progress = shorten(progress);
    if (tvg::equal(progress, builder.tween.progress)) return true;

    done();

    if (tvg::equal(progress, 1.0f)) frameNo = builder.tween.to;
    builder.tween.progress = progress;
    if (comp) comp->clear();  // clear synchronously

    TaskScheduler::request(this);

    return true;
}

bool LottieLoader::tween(float from, float to, float progress)
{
    builder.tween.off();  // Not allowed dynamic tweening during the new tween mode

    //tweening is not necessary
    if (tvg::zero(progress)) return frame(from);
    if (tvg::equal(progress, 1.0f)) return frame(to);

    done();

    progress = shorten(progress);
    frameNo = shorten(from);
    builder.tween.on(shorten(to), progress);
    if (comp) comp->clear();     //clear synchronously

    TaskScheduler::request(this);

    return true;
}

bool LottieLoader::quality(uint8_t value)
{
    if (!ready()) return false;
    if (comp->quality != value) {
        comp->quality = value;
        build = true;
    }
    return true;
}

void LottieLoader::resolver(std::function<void(const tvg::LottieAudioResolver&, void*)> func, void* data)
{
    builder.audioResolver = {std::move(func), data};
}

void LottieLoader::volume(float value)
{
    done();
    builder.volume = value;
}

float LottieLoader::volume()
{
    return builder.volume;
}


Result LottieLoader::staticColorFallback(bool enable)
{
    //Wait for a pending prepare/build so the flag is published without racing the worker task.
    sync();

    colorFallback = enable;
    if (!comp) return Result::InsufficientCondition;
    auto changed = comp->staticColorFallback != enable;
    if (changed) {
        comp->staticColorUsed = false;
        build = true;  //re-evaluate the current frame with the new mode
    }
    comp->staticColorFallback = enable;
    return Result::Success;
}


bool LottieLoader::staticColorUsed()
{
    sync();
    return comp && comp->staticColorUsed;
}


Result LottieLoader::imagePolicy(const tvg::LottieAnimation::ImagePolicy& value, bool& reused)
{
    // Join already submitted work without evaluating a superseded policy.
    done();
    reused = false;
    if (comp && !build && !comp->expressions && !comp->issueCount && !builder.tween.active &&
        !builder.resolver && !builder.audioResolver.func && !cancelled.load() && images.repeat(value)) {
        reused = true;
        return Result::Success;
    }
    auto result = images.policy(value);
    if (result != Result::Success) return result;
    if (comp) {
        comp->clear();
        cancelled.store(false);
        images.prune();
        build = true;
    }
    return Result::Success;
}


tvg::LottieAnimation::ImageIssue LottieLoader::imageIssue() const
{
    return images.issue();
}


Result LottieLoader::imageResult() const
{
    return images.result();
}


uint32_t LottieLoader::imageReports() const
{
    return images.reports();
}


bool LottieLoader::imageReport(uint32_t index, tvg::LottieAnimation::ImageReport& out) const
{
    return images.report(index, out);
}
