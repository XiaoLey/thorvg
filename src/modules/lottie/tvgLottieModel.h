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

#ifndef _TVG_LOTTIE_MODEL_H_
#define _TVG_LOTTIE_MODEL_H_

#include <algorithm>
#include <atomic>
#include <cmath>
#include "thorvg_lottie.h"
#include "tvgCommon.h"
#include "tvgStr.h"
#include "tvgText.h"
#include "tvgCompressor.h"
#include "tvgInlist.h"
#include "tvgRender.h"
#include "tvgLottieProperty.h"
#include "tvgLottieRenderPooler.h"
#include "tvgLottieTween.h"

#ifdef THORVG_MEDIA_LOADER_SUPPORT
    #include "thorvg_media.h"
#endif

struct LottieComposition;
struct LottieGroup;

struct LottieStroke
{
    struct DashAttr
    {
        LottieFloat offset = 0.0f;
        LottieFloat* values = nullptr;
        uint8_t size = 0;
        uint8_t allocated = 0;
    };

    virtual ~LottieStroke()
    {
        if (dashattr) delete[] dashattr->values;
        delete(dashattr);
    }

    LottieFloat& dashValue()
    {
        if (!dashattr) dashattr = new DashAttr;

        if (dashattr->size + 1 > dashattr->allocated) {
            dashattr->allocated = dashattr->size + 2;
            auto newValues = new LottieFloat[dashattr->allocated];
            for (uint8_t i = 0; i < dashattr->size; ++i) {
                newValues[i].copy(dashattr->values[i]);
            }
            delete[] dashattr->values;
            dashattr->values = newValues;
        }

        return dashattr->values[dashattr->size++];
    }


    LottieFloat& dashOffset()
    {
        if (!dashattr) dashattr = new DashAttr;
        return dashattr->offset;
    }

    LottieFloat width = 0.0f;
    DashAttr* dashattr = nullptr;
    float miterLimit = 0;
    StrokeCap cap = StrokeCap::Round;
    StrokeJoin join = StrokeJoin::Round;
};

struct LottieEffect
{
    enum Type : uint8_t {Unsupported = 0, Custom = 5, Tint = 20, Fill, Stroke, Tritone, DropShadow = 25, SetMatte = 28, GaussianBlur = 29, Puppet = 34};
    enum class Status : uint8_t {None, NoOp, Executed, Unsupported};

    LottieEffect(Type type) : type(type) {}
    virtual ~LottieEffect()
    {
        tvg::free(name);
        tvg::free(matchName);
    }

    char* name = nullptr;       // original display name
    char* matchName = nullptr;  // original match name
    unsigned long nm = 0;
    unsigned long mn = 0;
    int32_t ix = -1;
    int32_t rawType = -1;
    Type type;
    Status status = Status::None;  //classification of the effect for the current frame
    bool enable = true;
};


enum class LottiePropRead : uint8_t {Missing, Ok, Invalid};

static inline LottiePropRead _lottieReadFloat(LottieProperty* prop, float frame, LottieTween& tween, LottieExpressions* exps, float& out)
{
    if (!prop) return LottiePropRead::Missing;
    if (prop->type != LottieProperty::Type::Float) return LottiePropRead::Invalid;
    out = (*static_cast<LottieFloat*>(prop))(frame, tween, exps);
    return std::isfinite(out) ? LottiePropRead::Ok : LottiePropRead::Invalid;
}

static inline LottiePropRead _lottieReadInt(LottieProperty* prop, float frame, LottieTween& tween, LottieExpressions* exps, int& out)
{
    if (!prop) return LottiePropRead::Missing;
    if (prop->type != LottieProperty::Type::Integer) return LottiePropRead::Invalid;
    out = (*static_cast<LottieInteger*>(prop))(frame, tween, exps);
    return LottiePropRead::Ok;
}

static inline int _lottiePropNonZero(LottieProperty* prop, float frame, LottieTween& tween, LottieExpressions* exps)
{
    if (!prop) return 1;
    switch (prop->type) {
        case LottieProperty::Type::Float: return (*static_cast<LottieFloat*>(prop))(frame, tween, exps) != 0.0f;
        case LottieProperty::Type::Integer: return (*static_cast<LottieInteger*>(prop))(frame, tween, exps) != 0;
        case LottieProperty::Type::Scalar: {
            auto v = (*static_cast<LottieScalar*>(prop))(frame, tween, exps);
            return v.x != 0.0f || v.y != 0.0f;
        }
        case LottieProperty::Type::Vector: {
            auto v = (*static_cast<LottieVector*>(prop))(frame, tween, exps);
            return v.x != 0.0f || v.y != 0.0f;
        }
        case LottieProperty::Type::Color: {
            auto v = (*static_cast<LottieColor*>(prop))(frame, tween, exps);
            return v.r != 0 || v.g != 0 || v.b != 0;
        }
        default: return 1;
    }
}


struct LottieFxCustom : LottieEffect
{
    struct Property
    {
        LottieProperty* property;
        uint32_t index = 0;
        uint8_t rawType = 0;   // original effect property type (10 = layer reference)
        unsigned long nm = 0;  //encoded by djb2
        unsigned long mn = 0;  //encoded by djb2
        char* name = nullptr;
        char* matchName = nullptr;
    };

    enum class Kind : uint8_t {Controller, BoxBlur, HueSaturation};

    struct BoxBlur
    {
        float radius = 0.0f;
        int iterations = 0;       //rounded and clamped to 1..50
        int direction = 0;        //0: both, 1: horizontal, 2: vertical
    };

    struct HueSaturation
    {
        float hue = 0.0f;
        float saturation = 0.0f;
        float lightness = 0.0f;
        float colorizeHue = 0.0f;
        float colorizeSaturation = 0.0f;
        float colorizeLightness = 0.0f;
        int colorize = 0;
    };

    char* name = nullptr;
    Array<Property> props;

    LottieFxCustom() : LottieEffect(LottieEffect::Custom) {}

    Kind kind()
    {
        if (mn == djb2Encode("ADBE Box Blur2")) return Kind::BoxBlur;
        if (mn == djb2Encode("ADBE HUE SATURATION")) return Kind::HueSaturation;
        return Kind::Controller;
    }

    //Parameters are addressed by the JSON ix index; nm/mn are localized in exports.
    Property* propertyAtIndex(uint32_t index)
    {
        for (auto& p : props) {
            if (p.index == index) return &p;
        }
        return nullptr;
    }

    static LottiePropRead readFloat(Property* p, float frame, LottieTween& tween, LottieExpressions* exps, float& out)
    {
        return _lottieReadFloat(p ? p->property : nullptr, frame, tween, exps, out);
    }

    static LottiePropRead readInt(Property* p, float frame, LottieTween& tween, LottieExpressions* exps, int& out)
    {
        return _lottieReadInt(p ? p->property : nullptr, frame, tween, exps, out);
    }

    Status classifyBoxBlur(float frame, LottieTween& tween, LottieExpressions* exps, BoxBlur* out)
    {
        float radius = 0.0f;
        if (auto p = propertyAtIndex(1)) {
            if (readFloat(p, frame, tween, exps, radius) != LottiePropRead::Ok) {
                TVGLOG("LOTTIE", "Box Blur: invalid blur radius");
                return Status::Unsupported;
            }
        }
        float iterations = 3.0f;
        auto pIterations = propertyAtIndex(2);
        auto iter = pIterations ? readFloat(pIterations, frame, tween, exps, iterations) : LottiePropRead::Missing;
        if (iter == LottiePropRead::Invalid) {
            TVGLOG("LOTTIE", "Box Blur: invalid iterations");
            return Status::Unsupported;
        }
        int dimensions = 1;
        auto pDimensions = propertyAtIndex(3);
        auto dim = pDimensions ? readInt(pDimensions, frame, tween, exps, dimensions) : LottiePropRead::Missing;
        if (dim == LottiePropRead::Invalid) {
            TVGLOG("LOTTIE", "Box Blur: invalid blur dimensions");
            return Status::Unsupported;
        }
        int repeat = 0;
        auto pRepeat = propertyAtIndex(4);
        auto rep = pRepeat ? readInt(pRepeat, frame, tween, exps, repeat) : LottiePropRead::Missing;
        if (rep == LottiePropRead::Invalid) {
            TVGLOG("LOTTIE", "Box Blur: invalid repeat edge pixels");
            return Status::Unsupported;
        }
        for (auto& p : props) {
            if (p.index >= 1 && p.index <= 4) continue;
            if (_lottiePropNonZero(p.property, frame, tween, exps)) {
                TVGLOG("LOTTIE", "Box Blur: unsupported extra parameter %u", p.index);
                return Status::Unsupported;
            }
        }
        if (rep == LottiePropRead::Ok && repeat != 0) {
            TVGLOG("LOTTIE", "Box Blur: repeat edge pixels is not supported");
            return Status::Unsupported;
        }
        if (dim == LottiePropRead::Ok && (dimensions < 1 || dimensions > 3)) {
            TVGLOG("LOTTIE", "Box Blur: unsupported blur dimensions %d", dimensions);
            return Status::Unsupported;
        }
        if (radius <= 0.0f) return Status::NoOp;
        if (iter == LottiePropRead::Missing || dim == LottiePropRead::Missing) {
            TVGLOG("LOTTIE", "Box Blur: missing iterations or blur dimensions");
            return Status::Unsupported;
        }
        auto count = lroundf(iterations);
        if (count <= 0) return Status::NoOp;
        if (count > 50) count = 50;
        if (out) {
            out->radius = radius;
            out->iterations = int(count);
            out->direction = dimensions - 1;
        }
        return Status::Executed;
    }

    Status classifyHueSaturation(float frame, LottieTween& tween, LottieExpressions* exps, HueSaturation* out)
    {
        int channel = 1;
        if (auto p = propertyAtIndex(1)) {
            if (readInt(p, frame, tween, exps, channel) != LottiePropRead::Ok) {
                TVGLOG("LOTTIE", "Hue/Saturation: invalid channel control");
                return Status::Unsupported;
            }
        }
        if (channel != 1) {
            TVGLOG("LOTTIE", "Hue/Saturation: channel control %d is not supported", channel);
            return Status::Unsupported;
        }
        float hue = 0.0f, saturation = 0.0f, lightness = 0.0f;
        auto pHue = propertyAtIndex(3);
        if (!pHue || readFloat(pHue, frame, tween, exps, hue) != LottiePropRead::Ok) {
            TVGLOG("LOTTIE", "Hue/Saturation: missing or invalid master hue");
            return Status::Unsupported;
        }
        auto pSaturation = propertyAtIndex(4);
        if (!pSaturation || readFloat(pSaturation, frame, tween, exps, saturation) != LottiePropRead::Ok) {
            TVGLOG("LOTTIE", "Hue/Saturation: missing or invalid master saturation");
            return Status::Unsupported;
        }
        auto pLightness = propertyAtIndex(5);
        if (!pLightness || readFloat(pLightness, frame, tween, exps, lightness) != LottiePropRead::Ok) {
            TVGLOG("LOTTIE", "Hue/Saturation: missing or invalid master lightness");
            return Status::Unsupported;
        }
        int colorize = 0;
        if (auto p = propertyAtIndex(6)) {
            if (readInt(p, frame, tween, exps, colorize) != LottiePropRead::Ok || (colorize != 0 && colorize != 1)) {
                TVGLOG("LOTTIE", "Hue/Saturation: unsupported colorize mode");
                return Status::Unsupported;
            }
        }
        float colorizeHue = 0.0f, colorizeSaturation = 0.0f, colorizeLightness = 0.0f;
        float* colorizeValues[3] = {&colorizeHue, &colorizeSaturation, &colorizeLightness};
        for (uint32_t i = 0; i < 3; ++i) {
            auto p = propertyAtIndex(7 + i);
            if (!p) continue;
            if (readFloat(p, frame, tween, exps, *colorizeValues[i]) != LottiePropRead::Ok) {
                TVGLOG("LOTTIE", "Hue/Saturation: invalid colorize parameter %u", 7 + i);
                return Status::Unsupported;
            }
        }
        for (auto& p : props) {
            //ix2 is only an empty placeholder; ix10 is the non-visual ADBE Force CPU GPU switch.
            if (p.index >= 1 && p.index <= 10 && p.index != 2) continue;
            if (_lottiePropNonZero(p.property, frame, tween, exps)) {
                TVGLOG("LOTTIE", "Hue/Saturation: unsupported extra parameter %u", p.index);
                return Status::Unsupported;
            }
        }
        if (colorize == 0 && hue == 0.0f && saturation == 0.0f && lightness == 0.0f) return Status::NoOp;
        if (out) {
            out->hue = hue;
            out->saturation = saturation;
            out->lightness = lightness;
            out->colorize = colorize;
            out->colorizeHue = colorizeHue;
            out->colorizeSaturation = colorizeSaturation;
            out->colorizeLightness = colorizeLightness;
        }
        return Status::Executed;
    }

    Status classify(float frame, LottieTween& tween, LottieExpressions* exps, BoxBlur* blur = nullptr, HueSaturation* hs = nullptr)
    {
        switch (kind()) {
            case Kind::BoxBlur: return classifyBoxBlur(frame, tween, exps, blur);
            case Kind::HueSaturation: return classifyHueSaturation(frame, tween, exps, hs);
            default: return Status::NoOp;
        }
    }

    //Kept for callers that classify a custom effect without the builder context.
    bool unsupported(float frame)
    {
        LottieTween tween;
        return classify(frame, tween, nullptr) == Status::Unsupported;
    }

    ~LottieFxCustom()
    {
        for (auto& p : props) {
            delete (p.property);
            tvg::free(p.name);
            tvg::free(p.matchName);
        }
    }

    Property* property(int type)
    {
        LottieProperty* prop = nullptr;

        switch (type) {
            case 0: //slider
            case 1: prop = new LottieFloat; break; //angle
            case 2: prop = new LottieColor; break; //color
            case 3: prop = new LottieVector; break; //point
            case 4: //checkbox
            case 7: //dropdown
            case 10: prop = new LottieInteger; break;  //effect layer
            case 6: TVGLOG("LOTTIE", "custom ignored?"); break;
            default:
                TVGLOG("LOTTIE", "missing custom property = %d\n", type);
                return nullptr;
        }
        if (prop) {
            props.push({prop, });
            props.last().rawType = static_cast<uint8_t>(type);
            return &props.last();
        }
        return nullptr;
    }

    LottieProperty* property(const char* name)
    {
        auto id = djb2Encode(name);
        for (auto& p : props) {
            if (p.mn == id || p.nm == id) return p.property;
        }
        return nullptr;
    }
};

struct LottieFxFill : LottieEffect
{
    //LottieInteger mask;
    //LottieInteger allMask;
    LottieColor color;
    //LottieInteger invert;
    //LottieSlider hFeather;
    //LottieSlider vFeather;
    LottieFloat opacity;

    LottieFxFill() : LottieEffect(LottieEffect::Fill) {}
};

struct LottieFxStroke : LottieEffect
{
    LottieInteger mask;
    LottieInteger allMask;
    //LottieInteger sequential;
    LottieColor color;
    LottieFloat size;
    //LottieFloat hardness;    //should support with the blurness?
    LottieFloat opacity;
    LottieFloat begin;
    LottieFloat end;
    //LottieFloat space;
    //LottieInteger style;

    LottieFxStroke() : LottieEffect(LottieEffect::Stroke) {}
};

struct LottieFxTint : LottieEffect
{
    LottieColor black;
    LottieColor white;
    LottieFloat intensity;

    LottieFxTint() : LottieEffect(LottieEffect::Tint) {}
};

struct LottieFxTritone : LottieEffect
{
    LottieColor bright;
    LottieColor midtone;
    LottieColor dark;
    LottieOpacity blend = 0;

    LottieFxTritone() : LottieEffect(LottieEffect::Tritone) {}
};

struct LottieFxDropShadow : LottieEffect
{
    LottieColor color;
    LottieFloat opacity = 0;
    LottieFloat angle = 0.0f;
    LottieFloat distance = 0.0f;
    LottieFloat blurness = 0.0f;

    LottieFxDropShadow() : LottieEffect(LottieEffect::DropShadow) {}
};

struct LottieFxGaussianBlur : LottieEffect
{
    LottieFloat blurness = 0.0f;
    LottieInteger direction = 0;
    LottieInteger wrap = 0;

    LottieFxGaussianBlur() : LottieEffect(LottieEffect::GaussianBlur) {}
};


struct LottieFxPuppet : LottieEffect
{
    enum class MeshState : uint8_t {Empty, Corrupt, Valid};

    LottieFxPuppet() : LottieEffect(LottieEffect::Puppet) {}

    MeshState meshState() const
    {
        if (meshAtoms == 0) return MeshState::Empty;
        if (corrupt || validAtoms != meshAtoms) return MeshState::Corrupt;
        return MeshState::Valid;
    }

    uint32_t meshAtoms = 0;    //ADBE FreePin3 Mesh Atom entries found in the Mesh Group
    uint32_t validAtoms = 0;   //atoms with non-empty topology and a positive triangle count
    uint32_t posPins = 0;
    bool corrupt = false;
    bool badTopology = false;
    bool badTriangles = false;
    bool badPinTime = false;
};


struct LottieFxSetMatte : LottieEffect
{
    enum Channel : uint8_t {Red = 1, Green, Blue, Alpha, Luma, Hue, Lightness, Saturation, Full, Off};

    struct Values
    {
        int layer = 0;
        int channel = Off;
        bool invert = false;
        int sizePolicy = 1;
        int composite = 1;
        int premultiply = 1;
    };

    //ef uses ty=10 (layer reference) and ty=7 (integer dropdowns). Floats avoid the int8 truncation
    //of LottieInteger and support expressions returning a layer index.
    LottieFloat layer = 0.0f;        //1: Take Matte From Layer
    LottieFloat channel = 0.0f;      //2: Use For Matte
    LottieFloat invert = 0.0f;       //3: Invert Matte
    LottieFloat sizePolicy = 1.0f;   //4: If Layer Sizes Differ (1: Stretch To Fit)
    LottieFloat composite = 1.0f;    //5: Composite Matte with Original
    LottieFloat premultiply = 1.0f;  //6: Premultiply Matte Layer

    LottieFxSetMatte() : LottieEffect(LottieEffect::SetMatte) {}

    Status classify(float frame, LottieTween& tween, LottieExpressions* exps, Values& out)
    {
        float layerValue = 0.0f;
        if (_lottieReadFloat(&layer, frame, tween, exps, layerValue) != LottiePropRead::Ok || layerValue < 1.0f || layerValue > 32767.0f) {
            TVGLOG("LOTTIE", "Set Matte: invalid source layer index");
            return Status::Unsupported;
        }
        float channelValue = 0.0f;
        if (_lottieReadFloat(&channel, frame, tween, exps, channelValue) != LottiePropRead::Ok) {
            TVGLOG("LOTTIE", "Set Matte: missing or invalid matte channel");
            return Status::Unsupported;
        }
        auto channelType = int(lroundf(channelValue));
        if (channelType < Red || channelType > Off) {
            TVGLOG("LOTTIE", "Set Matte: unsupported matte channel");
            return Status::Unsupported;
        }
        if (channelType >= Red && channelType <= Blue) {
            TVGLOG("LOTTIE", "Set Matte: R/G/B matte channels are not implemented");
            return Status::Unsupported;
        }
        if (channelType >= Hue && channelType <= Saturation) {
            TVGLOG("LOTTIE", "Set Matte: Hue/Lightness/Saturation matte channels are not implemented");
            return Status::Unsupported;
        }
        float invertValue = 1.0f;
        if (_lottieReadFloat(&invert, frame, tween, exps, invertValue) != LottiePropRead::Ok || (invertValue != 0.0f && invertValue != 1.0f)) {
            TVGLOG("LOTTIE", "Set Matte: invalid invert option");
            return Status::Unsupported;
        }
        float sizeValue = 1.0f;
        if (_lottieReadFloat(&sizePolicy, frame, tween, exps, sizeValue) != LottiePropRead::Ok || sizeValue != 1.0f) {
            TVGLOG("LOTTIE", "Set Matte: unsupported layer size policy");
            return Status::Unsupported;
        }
        float compositeValue = 1.0f;
        if (_lottieReadFloat(&composite, frame, tween, exps, compositeValue) != LottiePropRead::Ok || compositeValue != 1.0f) {
            TVGLOG("LOTTIE", "Set Matte: compositing the matte without the original is not supported");
            return Status::Unsupported;
        }
        float premultiplyValue = 1.0f;
        if (_lottieReadFloat(&premultiply, frame, tween, exps, premultiplyValue) != LottiePropRead::Ok || premultiplyValue != 1.0f) {
            TVGLOG("LOTTIE", "Set Matte: premultiplying the matte layer is not supported");
            return Status::Unsupported;
        }
        out.layer = int(lroundf(layerValue));
        out.channel = channelType;
        out.invert = (invertValue != 0.0f);
        out.sizePolicy = int(lroundf(sizeValue));
        out.composite = int(lroundf(compositeValue));
        out.premultiply = int(lroundf(premultiplyValue));
        return Status::Executed;
    }
};


struct LottieMask
{
    LottiePathSet pathset;
    LottieFloat expand = 0.0f;
    LottieOpacity opacity = 255;
    MaskMethod method;
    bool inverse = false;
};

// Property (Slot) Override Helper
struct LottieOverride
{
    // Applies a slot property override to the first target with a matching sid.
    // The original property is either saved as a backup or released before the
    // override is copied into the target.
    template<typename T>
    static bool apply(T& target, LottieProperty* prop, LottieProperty*& backup, bool release)
    {
        if (target.sid != prop->sid) return false;
        if (release) target.release();
        else backup = new T(target);
        target.copy(*static_cast<T*>(prop), false);
        return true;
    }

#define OVERRIDE(target) LottieOverride::apply(target, prop, backup, release)
};

struct LottieObject
{
    enum Type : uint8_t
    {
        Composition = 0,
        Layer,
        Group,
        Transform,
        SolidFill,
        SolidStroke,
        GradientFill,
        GradientStroke,
        Rect,
        Ellipse,
        Path,
        Polystar,
        Image,
        Trimpath,
        Text,
        Repeater,
        RoundedCorner,
        OffsetPath,
        PuckerBloat,
        ZigZag,
        TextRange,
        Audio
    };

    LottieObject(Type type) : type(type) {}
    virtual ~LottieObject()
    {
        tvg::free(name);
        tvg::free(matchName);
    }

    virtual LottieProperty* override(LottieProperty* prop, bool release)
    {
        TVGERR("LOTTIE", "Unsupported slot type");
        return nullptr;
    }

    virtual bool mergeable() { return false; }
    virtual LottieProperty* property(uint16_t ix) { return nullptr; }

    unsigned long id = 0;      //unique id by name generated by djb2 encoding
    char* name = nullptr;      // original display name
    char* matchName = nullptr; // original match name
    int32_t propertyIndex = -1; // AE property index (the JSON ix field)
    int32_t order = 0;         // original 1-based order among siblings, before render reordering
    LottieGroup* container = nullptr; // structural owner, independent of layer parenting
    Type type;
    bool hidden = false;       //remove?
};


struct LottieGlyph
{
    Array<LottieObject*> children;   //glyph shapes.
    float width;
    char* code = nullptr;
    char* family = nullptr;
    char* style = nullptr;
    uint16_t size;
    uint8_t len;

    bool prepare()
    {
        len = code ? strlen(code) : 0;
        return len > 0;
    }

    ~LottieGlyph()
    {
        for (auto& p : children) delete (p);
        tvg::free(code);
        tvg::free(family);
        tvg::free(style);
    }
};


struct LottieTextRange : LottieObject
{
    enum Based : uint8_t { Chars = 1, CharsExcludingSpaces, Words, Lines };
    enum Shape : uint8_t { Square = 1, RampUp, RampDown, Triangle, Round, Smooth };
    enum Unit : uint8_t { Percent = 1, Index };

    LottieTextRange() : LottieObject(LottieObject::TextRange)
    {
        style.flags.fillColor = 0;
        style.flags.strokeColor = 0;
        style.flags.strokeWidth = 0;
    }

    struct {
        LottieColor fillColor = RGB32{255, 255, 255};
        LottieColor strokeColor = RGB32{255, 255, 255};
        LottieVector position = Point{0, 0};
        LottieScalar scale = Point{100, 100};
        LottieFloat letterSpace = 0.0f;
        LottieFloat lineSpace = 0.0f;
        LottieFloat strokeWidth = 0.0f;
        LottieFloat rotation = 0.0f;
        LottieOpacity fillOpacity = 255;
        LottieOpacity strokeOpacity = 255;
        LottieOpacity opacity = 255;
        struct {
            bool fillColor : 1;
            bool strokeColor : 1;
            bool strokeWidth : 1;
        } flags;
    } style;

    LottieFloat offset = 0.0f;
    LottieFloat maxEase = 0.0f;
    LottieFloat minEase = 0.0f;
    LottieFloat maxAmount = 0.0f;
    LottieFloat smoothness = 100.0f;
    LottieFloat start = 0.0f;
    LottieFloat end = 100.0f;
    Based based = Chars;
    Shape shape = Square;
    Unit rangeUnit = Percent;
    uint8_t random = 0;
    bool expressible = false;

    float factor(float frameNo, float totalLen, float idx);

    void color(float frameNo, RGB32& fillColor, RGB32& strokeColor, float factor, LottieTween& tween, LottieExpressions* exps)
    {
        if (style.flags.fillColor) {
            fillColor = tvg::lerp(fillColor, style.fillColor(frameNo, tween, exps), factor);
        }
        if (style.flags.strokeColor) {
            strokeColor = tvg::lerp(strokeColor, style.strokeColor(frameNo, tween, exps), factor);
        }
    }

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        OVERRIDE(style.fillColor) || OVERRIDE(style.strokeColor) || OVERRIDE(style.position) || OVERRIDE(style.scale) || OVERRIDE(style.rotation) || OVERRIDE(style.letterSpace) ||
        OVERRIDE(style.lineSpace) || OVERRIDE(style.strokeWidth) || OVERRIDE(style.fillOpacity) || OVERRIDE(style.strokeOpacity) || OVERRIDE(style.opacity) ||
        OVERRIDE(offset) || OVERRIDE(maxEase) || OVERRIDE(minEase) || OVERRIDE(maxAmount) || OVERRIDE(smoothness) || OVERRIDE(start) || OVERRIDE(end);
        return backup;
    }
};


struct LottieFont
{
    enum Origin : uint8_t {Local = 0, CssURL, ScriptURL, FontURL};

    ~LottieFont()
    {
        if (prepared) {
            if (path) Text::unload(name);
            else Text::load(name, nullptr, size, mime, false);
        }
        // Prepared embedded data is owned by the font loader.
        if (path || !prepared) tvg::free(b64src);

        for (auto& p : chars) delete (p);
        tvg::free(style);
        tvg::free(family);
        tvg::free(name);
        tvg::free(mime);
    }

    char* b64src = nullptr;
    Array<LottieGlyph*> chars;
    char* name = nullptr;
    char* family = nullptr;
    char* style = nullptr;
    char* mime = nullptr;
    uint32_t size = 0;
    float ascent = 0.0f;
    Origin origin = Local;
    bool path = false;  // true if the b64src is path
    bool prepared = false;

    void prepare()
    {
        if (prepared) return;
        if (path) prepared = (Text::load(b64src) == Result::Success);
        else prepared = (TextImpl::load(name, b64src, size, mime, Ownership::Transfer) == Result::Success);
    }
};

struct LottieMarker
{
    char* name = nullptr;
    float time = 0.0f;
    float duration = 0.0f;
    
    ~LottieMarker()
    {
        tvg::free(name);
    }
};


struct LottieTextFollowPath
{
private:
    RenderPath path;
    PathCommand* cmds;
    uint32_t cmdsCnt;
    Point* pts;
    Point* start;
    float totalLen;
    float currentLen;
    Point split(float dLen, float lenSearched, float& angle);
    void rewind();

public:
    LottieFloat firstMargin = 0.0f;
    LottieInteger perpendicular = 0;
    LottieMask* mask;
    int8_t maskIdx = -1;

    Point position(float lenSearched, float& angle);
    float prepare(LottieMask* mask, float frameNo, float scale, LottieTween& tween, LottieExpressions* exps);
};


struct LottieText : LottieObject, LottieRenderPooler<tvg::Shape>
{
    struct AlignOption
    {
        enum Group : uint8_t { Chars = 1, Word = 2, Line = 3, All = 4 };
        Group group = Chars;
        LottieScalar anchor = Point{0.0f, 0.0f};
    } alignOp;

    LottieText() : LottieObject(LottieObject::Text) {}

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        OVERRIDE(doc) || OVERRIDE(alignOp.anchor);
        return backup;
    }

    LottieProperty* property(uint16_t ix) override
    {
        if (doc.ix == ix) return &doc;
        return nullptr;
    }

    LottieTextDoc doc;
    LottieFont* font = nullptr;
    LottieTextFollowPath* follow = nullptr;
    Array<LottieTextRange*> ranges;

    ~LottieText()
    {
        for (auto& p : ranges) delete (p);
        delete(follow);
    }
};


struct LottieTrimpath : LottieObject
{
    enum Type : uint8_t { Simultaneous = 1, Individual = 2 };

    LottieTrimpath() : LottieObject(LottieObject::Trimpath) {}

    bool mergeable() override
    {
        if (!start.frames && start.value == 0.0f && !end.frames && end.value == 100.0f && !offset.frames && offset.value == 0.0f) return true;
        return false;
    }

    LottieProperty* property(uint16_t ix) override
    {
        if (start.ix == ix) return &start;
        if (end.ix == ix) return &end;
        if (offset.ix == ix) return &offset;
        return nullptr;
    }

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        OVERRIDE(start) || OVERRIDE(end) || OVERRIDE(offset);
        return backup;
    }

    void segment(float frameNo, float& start, float& end, LottieTween& tween, LottieExpressions* exps);

    LottieFloat start = 0.0f;
    LottieFloat end = 100.0f;
    LottieFloat offset = 0.0f;
    Type type = Simultaneous;
};


struct LottieShape : LottieObject, LottieRenderPooler<Shape>
{
    bool clockwise = true;   //clockwise or counter-clockwise

    virtual ~LottieShape() {}

    bool mergeable() override
    {
        return true;
    }

    LottieShape(LottieObject::Type type) : LottieObject(type) {}
};


struct LottieRoundedCorner : LottieObject
{
    LottieRoundedCorner() : LottieObject(LottieObject::RoundedCorner) {}

    LottieProperty* property(uint16_t ix) override
    {
        if (radius.ix == ix) return &radius;
        return nullptr;
    }

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        OVERRIDE(radius);
        return backup;
    }

    LottieFloat radius = 0.0f;
};


struct LottiePath : LottieShape
{
    LottiePath() : LottieShape(LottieObject::Path) {}

    LottieProperty* property(uint16_t ix) override
    {
        if (pathset.ix == ix) return &pathset;
        return nullptr;
    }

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        OVERRIDE(pathset);
        return backup;
    }

    LottiePathSet pathset;
};


struct LottieRect : LottieShape
{
    LottieRect() : LottieShape(LottieObject::Rect) {}

    LottieProperty* property(uint16_t ix) override
    {
        if (position.ix == ix) return &position;
        if (size.ix == ix) return &size;
        if (radius.ix == ix) return &radius;
        return nullptr;
    }

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        OVERRIDE(position) || OVERRIDE(size) || OVERRIDE(radius);
        return backup;
    }

    LottieVector position = Point{0.0f, 0.0f};
    LottieScalar size = Point{0.0f, 0.0f};
    LottieFloat radius = 0.0f;       //rounded corner radius
};


struct LottiePolyStar : LottieShape
{
    enum Type : uint8_t {Star = 1, Polygon};

    LottiePolyStar() : LottieShape(LottieObject::Polystar) {}

    LottieProperty* property(uint16_t ix) override
    {
        if (position.ix == ix) return &position;
        if (innerRadius.ix == ix) return &innerRadius;
        if (outerRadius.ix == ix) return &outerRadius;
        if (innerRoundness.ix == ix) return &innerRoundness;
        if (outerRoundness.ix == ix) return &outerRoundness;
        if (rotation.ix == ix) return &rotation;
        if (ptsCnt.ix == ix) return &ptsCnt;
        return nullptr;
    }

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        OVERRIDE(position) || OVERRIDE(innerRadius) || OVERRIDE(outerRadius) || OVERRIDE(innerRoundness) || OVERRIDE(outerRoundness) || OVERRIDE(rotation) || OVERRIDE(ptsCnt);
        return backup;
    }

    LottieVector position = Point{0.0f, 0.0f};
    LottieFloat innerRadius = 0.0f;
    LottieFloat outerRadius = 0.0f;
    LottieFloat innerRoundness = 0.0f;
    LottieFloat outerRoundness = 0.0f;
    LottieFloat rotation = 0.0f;
    LottieFloat ptsCnt = 0.0f;
    Type type = Polygon;
};


struct LottieEllipse : LottieShape
{
    LottieEllipse() : LottieShape(LottieObject::Ellipse) {}

    LottieProperty* property(uint16_t ix) override
    {
        if (position.ix == ix) return &position;
        if (size.ix == ix) return &size;
        return nullptr;
    }

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        OVERRIDE(position) || OVERRIDE(size);
        return backup;
    }

    LottieVector position = Point{0.0f, 0.0f};
    LottieScalar size = Point{0.0f, 0.0f};
};


struct LottieTransform : LottieObject
{
    struct SeparateCoord
    {
        LottieFloat x = 0.0f;
        LottieFloat y = 0.0f;
    };

    SeparateCoord* separateCoord()
    {
        if (!coords) coords = new SeparateCoord;
        return coords;
    }

    ~LottieTransform()
    {
        delete(coords);
        delete (ddd);
    }

    LottieTransform() : LottieObject(LottieObject::Transform) {}

    bool mergeable() override
    {
        return true;
    }

    LottieProperty* property(uint16_t ix) override
    {
        if (position.ix == ix) return &position;
        if (rotation.ix == ix) return &rotation;
        if (scale.ix == ix) return &scale;
        if (anchor.ix == ix) return &anchor;
        if (opacity.ix == ix) return &opacity;
        if (skewAngle.ix == ix) return &skewAngle;
        if (skewAxis.ix == ix) return &skewAxis;
        if (coords) {
            if (coords->x.ix == ix) return &coords->x;
            if (coords->y.ix == ix) return &coords->y;
        }
        return nullptr;
    }

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        OVERRIDE(rotation) || OVERRIDE(scale) || OVERRIDE(position) || OVERRIDE(anchor) || OVERRIDE(opacity) || OVERRIDE(skewAngle) || OVERRIDE(skewAxis);
        return backup;
    }

    LottieVector position = Point{0.0f, 0.0f};
    LottieFloat rotation = 0.0f;           //z rotation
    LottieScalar scale = Point{100.0f, 100.0f};
    LottieScalar anchor = Point{0.0f, 0.0f};
    LottieOpacity opacity = 255;
    LottieFloat skewAngle = 0.0f;
    LottieFloat skewAxis = 0.0f;

    SeparateCoord* coords = nullptr;       //either a position or separate coordinates

    struct Dimension3
    {
        LottieFloat rx = 0.0f, ry = 0.0f;  // use the rotation for z rotation
        LottieScalar3 orient = {};
    }* ddd = nullptr;
};


struct LottieSolid : LottieObject 
{
    LottieSolid(LottieObject::Type type) : LottieObject(type) {}

    LottieColor color = RGB32{255, 255, 255};
    LottieOpacity opacity = 255;

    LottieProperty* property(uint16_t ix) override
    {
        if (color.ix == ix) return &color;
        if (opacity.ix == ix) return &opacity;
        return nullptr;
    }

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        OVERRIDE(color) || OVERRIDE(opacity);
        return backup;
    }
};


struct LottieSolidStroke : LottieSolid, LottieStroke
{
    LottieSolidStroke() : LottieSolid(LottieObject::SolidStroke) {}

    LottieProperty* property(uint16_t ix) override
    {
        if (width.ix == ix) return &width;
        if (dashattr) {
            for (uint8_t i = 0; i < dashattr->size ; ++i)
                if (dashattr->values[i].ix == ix) return &dashattr->values[i];
        }
        return LottieSolid::property(ix);
    }

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        if (OVERRIDE(width)) return backup;
        return LottieSolid::override(prop, release);
    }
};


struct LottieSolidFill : LottieSolid
{
    LottieSolidFill() : LottieSolid(LottieObject::SolidFill) {}

    FillRule rule = FillRule::NonZero;
};


struct LottieGradient : LottieObject
{
    LottieGradient(LottieObject::Type type) : LottieObject(type) {}

    bool prepare()
    {
        if (!colorStops.populated) {
            auto count = colorStops.count;  //colorstop count can be modified after population
            if (colorStops.frames) {
                // every keyframe must have enough stops for the shared count.
                colorStops.count = UINT16_MAX;
                for (auto& v : *colorStops.frames) {
                    colorStops.count = std::min<uint32_t>(colorStops.count, populate(v.value, count));
                }
            } else {
                colorStops.count = populate(colorStops.value, count);
            }
            colorStops.populated = true;
        }
        if (start.frames || end.frames || height.frames || angle.frames || opacity.frames || colorStops.frames) return true;
        return false;
    }

    LottieProperty* property(uint16_t ix) override
    {
        if (start.ix == ix) return &start;
        if (end.ix == ix) return &end;
        if (height.ix == ix) return &height;
        if (angle.ix == ix) return &angle;
        if (opacity.ix == ix) return &opacity;
        if (colorStops.ix == ix) return &colorStops;
        return nullptr;
    }

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        if (OVERRIDE(colorStops)) prepare();
        else OVERRIDE(opacity) || OVERRIDE(start) || OVERRIDE(end) || OVERRIDE(height) || OVERRIDE(angle);
        return backup;
    }

    uint32_t populate(ColorStop& color, size_t count);
    Fill* fill(float frameNo, uint8_t opacity, LottieTween& tween, LottieExpressions* exps);

    LottieScalar start = Point{0.0f, 0.0f};
    LottieScalar end = Point{0.0f, 0.0f};
    LottieFloat height = 0.0f;
    LottieFloat angle = 0.0f;
    LottieOpacity opacity = 255;
    LottieColorStop colorStops;
    uint8_t id = 0; //1: linear, 2: radial
    bool opaque = true; //fully opaque or not
};


struct LottieGradientFill : LottieGradient
{
    LottieGradientFill() : LottieGradient(LottieObject::GradientFill) {}

    FillRule rule = FillRule::NonZero;
};


struct LottieGradientStroke : LottieGradient, LottieStroke
{
    LottieGradientStroke() : LottieGradient(LottieObject::GradientStroke) {}

    LottieProperty* property(uint16_t ix) override
    {
        if (width.ix == ix) return &width;
        if (dashattr) {
            for (uint8_t i = 0; i < dashattr->size ; ++i)
                if (dashattr->values[i].ix == ix) return &dashattr->values[i];
        }
        return LottieGradient::property(ix);
    }

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        if (OVERRIDE(width)) return backup;
        return LottieGradient::override(prop, release);
    }
};

struct LottieImage : LottieObject
{
#ifdef THORVG_MEDIA_LOADER_SUPPORT
    Video* video = nullptr;
#endif
    Picture* picture = nullptr;
    LottieAsset asset;
    uint64_t assetHash1 = 0;
    uint64_t assetHash2 = 0;
    uint32_t jpegWidth = 0, jpegHeight = 0;
    bool assetHashed = false;
    bool valid = false;
    bool playing = false;

    LottieImage() : LottieObject(LottieObject::Image) {}

    ~LottieImage()
    {
        release();
    }

    void release()
    {
#ifdef THORVG_MEDIA_LOADER_SUPPORT
        delete (video);
        video = nullptr;
        picture = nullptr;
#else
        if (picture) {
            picture->unref();
            picture = nullptr;
        }
#endif
    }

    void volume(TVG_UNUSED float value)
    {
#ifdef THORVG_MEDIA_LOADER_SUPPORT
        if (!video) return;
        video->volume(tvg::clamp(value, 0.0f, 1.0f));
#endif
    }

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieImage::release();

        LottieProperty* backup = nullptr;
        OVERRIDE(asset);
        valid = playing = false;
        assetHashed = false;
        assetHash1 = assetHash2 = 0;
        return backup;
    }

    void stop()
    {
#ifdef THORVG_MEDIA_LOADER_SUPPORT
        if (playing) {
            video->stop();
            playing = false;
        }
#endif
    }

    void play(TVG_UNUSED float progress)
    {
#ifdef THORVG_MEDIA_LOADER_SUPPORT
        // tolerance for seeking, to avoid unnecessary seek calls
        auto time = video->time();
        auto seek = progress * video->duration();
        if (fabsf(time - seek) > 1.0f) video->seek(seek);
        if (!playing) {
            video->play();
            playing = true;
        }
#endif
    }

    Picture* get(const AssetResolver* resolver);
};

struct LottieAudio : LottieObject
{
    AssetSrc src;

    LottieAudio() : LottieObject(LottieObject::Audio) {}

    // TODO: override?
};

struct LottieRepeater : LottieObject
{
    LottieRepeater() : LottieObject(LottieObject::Repeater) {}

    LottieProperty* property(uint16_t ix) override
    {
        if (copies.ix == ix) return &copies;
        if (offset.ix == ix) return &offset;
        if (position.ix == ix) return &position;
        if (rotation.ix == ix) return &rotation;
        if (scale.ix == ix) return &scale;
        if (anchor.ix == ix) return &anchor;
        if (startOpacity.ix == ix) return &startOpacity;
        if (endOpacity.ix == ix) return &endOpacity;
        return nullptr;
    }

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        OVERRIDE(copies) || OVERRIDE(offset) || OVERRIDE(position) || OVERRIDE(rotation) || OVERRIDE(scale) || OVERRIDE(anchor) || OVERRIDE(startOpacity) || OVERRIDE(endOpacity);
        return backup;
    }

    LottieFloat copies = 0.0f;
    LottieFloat offset = 0.0f;

    //Transform
    LottieVector position = Point{0.0f, 0.0f};
    LottieFloat rotation = 0.0f;
    LottieScalar scale = Point{100.0f, 100.0f};
    LottieScalar anchor = Point{0.0f, 0.0f};
    LottieOpacity startOpacity = 255;
    LottieOpacity endOpacity = 255;
    bool inorder = true;        //true: higher,  false: lower
};

struct LottieOffsetPath : LottieObject
{
    LottieOffsetPath() : LottieObject(LottieObject::OffsetPath) {}

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        OVERRIDE(offset) || OVERRIDE(miterLimit);
        return backup;
    }

    LottieFloat offset = 0.0f;
    LottieFloat miterLimit = 4.0f;
    StrokeJoin join = StrokeJoin::Miter;
};

struct LottiePuckerBloat : LottieObject
{
    LottiePuckerBloat() : LottieObject(LottieObject::PuckerBloat) {}

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        OVERRIDE(amount);
        return backup;
    }

    LottieFloat amount = 0.0f;
};

struct LottieZigZag : LottieObject
{
    LottieZigZag() : LottieObject(LottieObject::ZigZag) {}

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        OVERRIDE(amplitude);
        return backup;
    }

    LottieFloat amplitude = 0.0f;
    LottieInteger frequency = 0;
    LottieInteger point = 1; //1: corner, 2: smooth
};

struct LottieGroup : LottieObject, LottieRenderPooler<tvg::Shape>
{
    LottieGroup(LottieObject::Type type = LottieObject::Group);

    virtual ~LottieGroup()
    {
        clear();
    }

    void clear();
    void prepare();
    bool mergeable() override { return allowMerge; }
    LottieProperty* property(uint16_t ix) override;

    LottieObject* content(unsigned long id)
    {
        if (this->id == id) return this;

        //source has children, find recursively.
        for (auto child : children) {
            if (child->type == LottieObject::Type::Group || child->type == LottieObject::Type::Layer) {
                if (auto ret = static_cast<LottieGroup*>(child)->content(id)) return ret;
            } else if (child->id == id) return child;
        }
        return nullptr;
    }

    Scene* scene = nullptr;
    Array<LottieObject*> children;
    BlendMethod blendMethod = BlendMethod::Normal;

    bool reqFragment : 1;   // requirement to fragment the render context
    bool builded : 1;       // completed in building the composition.
    bool building : 1;      // currently building the composition (cyclic reference guard).
    bool trimpath : 1;      // this group has a trimpath.
    bool visible : 1;       // this group has visible contents.
    bool allowMerge : 1;    // if this group is consisted of simple (transformed) shapes.
};

struct LottieRootLayer : LottieGroup
{
    LottieFloat timeRemap = -1.0f;

    float timeStretch = 1.0f;
    float w = 0.0f, h = 0.0f;
    float inPoint = 0.0f;   // frame when the layer becomes visible
    float outPoint = 0.0f;  // frame when the layer becomes invisible
    float startFrame = 0.0f;

    bool effect = false;  // true if any effect is activated in its tree

    LottieRootLayer(LottieObject::Type type = LottieObject::Composition) : LottieGroup(type) {}

    float remap(LottieComposition* comp, float frameNo, LottieExpressions* exp);
    LottieLayer* layerById(unsigned long id);
    LottieLayer* layerByIdx(int16_t ix);

    LottieProperty* override(LottieProperty* prop, bool release) override
    {
        LottieProperty* backup = nullptr;
        OVERRIDE(timeRemap);
        return backup;
    }
};

struct LottieLayer : LottieRootLayer
{
    enum Type : uint8_t {Precomp = 0, Solid, Image, Null, Shape, Text, Audio};

    LottieLayer();
    ~LottieLayer();

    bool mergeable() override { return false; }
    void prepare(RGB32* color = nullptr);
    void invalidate();
    LottieProperty* property(uint16_t ix) override;

    LottieLayer* parent = nullptr;
    LottieRootLayer* precomp = nullptr;  // precompositor, the current layer is belonges.
    LottieTransform* transform = nullptr;
    Array<LottieMask*> masks;
    Array<LottieEffect*> effects;
    LottieLayer* matteTarget = nullptr;

    LottieRenderPooler<tvg::Shape> statical;  //static pooler for solid fill and clipper

    struct AudioControl {
        LottieFloat volume = 100.0f;
        float prevVolume = -1.0f;
        bool prevActive = false;
    } *audioCtrl = nullptr;

    unsigned long rid = 0;      //pre-composition reference id.
    int16_t mix = -1;           //index of the matte layer.
    int16_t pix = -1;           //index of the parent layer.
    int16_t ix = -1;            //index of the current layer.

    struct {
        uint32_t revision = 0;
        Matrix matrix;
        uint8_t opacity;
    } cache;

    MaskMethod matteType = MaskMethod::None;
    Type type = Null;
    bool autoOrient : 1;
    bool matteSrc : 1;

    AudioControl* audio()
    {
        if (!audioCtrl) audioCtrl = new AudioControl;
        return audioCtrl;
    }

    LottieEffect* effectById(unsigned long id)
    {
        for (auto& p : effects) {
            if (id == p->nm || id == p->mn) return p;
        }
        return nullptr;
    }

    LottieEffect* effectByIdx(int16_t ix)
    {
        for (auto& p : effects) {
            if (ix == p->ix) return p;
        }
        return nullptr;
    }
};

#undef OVERRIDE

struct LottieSlot
{
    struct Pair
    {
        LottieObject* obj;
        LottieProperty* prop;
    };

    void add(uint32_t slotcode, LottieProperty* prop);
    void apply(LottieProperty* prop, bool byDefault = false);
    void reset();

    LottieSlot(LottieLayer* layer, LottieObject* parent, unsigned long sid, LottieObject* obj, LottieProperty::Type type) : context{layer, parent}, sid(sid), type(type)
    {
        pairs.push({obj, nullptr});
    }

    ~LottieSlot()
    {
        if (!overridden) return;
        for (auto& pair : pairs) delete (pair.prop);
    }

    struct {
        LottieLayer* layer;
        LottieObject* parent;
    } context;

    unsigned long sid;    // djb2 encoded
    Array<Pair> pairs;    // object-property pairs that can be overridden by this slot
    LottieProperty::Type type;

    bool overridden = false;
};


struct LottieComposition
{
    ~LottieComposition();

    using Issue = tvg::LottieAnimation::Issue;
    tvg::LottieAnimation::Diagnostic issues[32];
    uint32_t issueCount = 0;
    float requestedFrame = 0;
    std::atomic<bool>* cancelled = nullptr;
    uint32_t remaining = 0;

    void report(Issue code, LottieLayer* layer, int index, int type)
    {
        auto id = static_cast<uint32_t>(layer->precomp ? layer->precomp->id : 0);
        for (uint32_t i = 0; i < issueCount; ++i) {
            auto& d = issues[i];
            if (d.code == code && d.layer == layer->ix && d.index == index && d.type == type && d.composition == id) return;
        }
        if (issueCount == 32) {
            issues[31] = {Issue::Truncated, -1, -1, -1, requestedFrame, 0};
            return;
        }
        issues[issueCount++] = {code, layer->ix, index, type, requestedFrame, id};
    }

    void clear()
    {
        if (root && root->scene) root->scene->remove();
    }

    float duration() const
    {
        return frameCnt() / frameRate;  // in second
    }

    float frameAtTime(float timeInSec) const
    {
        auto p = timeInSec / duration();
        if (p < 0.0f) p = 0.0f;
        return p * frameCnt();
    }

    float timeAtFrame(float frameNo)
    {
        return (frameNo - root->inPoint) / frameRate;
    }

    float frameCnt() const
    {
        return root->outPoint - root->inPoint;
    }

    LottieLayer* asset(unsigned long id)
    {
        for (auto obj : assets) {
            if (obj->id == id && obj->type == LottieObject::Layer) return static_cast<LottieLayer*>(obj);
        }
        return nullptr;
    }

    void clamp(float& frameNo)
    {
        frameNo += root->inPoint;
        if (frameNo < root->inPoint) frameNo = root->inPoint;
        if (frameNo > root->outPoint - 1.0f) frameNo = root->outPoint - 1.0f;
    }

    LottieRootLayer* root = nullptr;
    char* name = nullptr;
    float w, h;
    float frameRate;
    Array<LottieObject*> assets;
    Array<LottieInterpolator*> interpolators;
    Array<LottieFont*> fonts;
    Array<LottieSlot*> slots;
    Array<LottieMarker*> markers;
    bool expressions = false;
    bool initiated = false;
    uint8_t quality = 50;
    bool staticColorFallback = false;   // caller opted in to static RGBA fallback for missing color controllers
    bool staticColorUsed = false;       // a static RGBA fallback was actually used this session
};

#endif //_TVG_LOTTIE_MODEL_H_
