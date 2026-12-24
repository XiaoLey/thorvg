/*
 * Copyright (c) 2024 - 2026 the ThorVG project. All rights reserved.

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

#ifndef _TVG_LOTTIE_EXPRESSIONS_H_
#define _TVG_LOTTIE_EXPRESSIONS_H_

#include "tvgArray.h"
#include "tvgCommon.h"
#include "tvgLottieCommon.h"

struct LottieExpression;
struct LottieComposition;
struct LottieRootLayer;
struct LottieModifier;

#ifdef THORVG_LOTTIE_EXPRESSIONS_SUPPORT

#include "jerryscript.h"
#include <algorithm>
#include <limits>
#include <type_traits>

struct LottieExpressions
{
    static LottieExpressions* instance();
    static void retrieve(LottieExpressions* instance);

    template<typename Property, typename NumType>
    bool result(float frameNo, NumType& out, LottieExpression* exp)
    {
        Evaluation eval(*this, frameNo, exp);
        float n;
        if (!eval.numbers(&n, 1, 1)) return false;
        if (std::is_integral<NumType>::value) {
            if (double(n) < std::numeric_limits<NumType>::lowest() || double(n) > std::numeric_limits<NumType>::max()) return false;
        }
        out = static_cast<NumType>(n);
        return eval.valid = true;
    }

    template<typename Property>
    bool result(float frameNo, uint8_t& out, LottieExpression* exp)
    {
        Evaluation eval(*this, frameNo, exp);
        float n;
        if (!eval.numbers(&n, 1, 1)) return false;
        out = static_cast<uint8_t>(std::min(100.0f, std::max(0.0f, n)) * 2.55f);
        return eval.valid = true;
    }

    template<typename Property>
    bool result(float frameNo, Point& out, LottieExpression* exp)
    {
        Evaluation eval(*this, frameNo, exp);
        float v[3];
        if (!eval.numbers(v, 2, 3)) return false;
        out = {v[0], v[1]};
        return eval.valid = true;
    }

    template<typename Property>
    bool result(float frameNo, Point3& out, LottieExpression* exp)
    {
        Evaluation eval(*this, frameNo, exp);
        float v[3];
        if (!eval.numbers(v, 3, 3)) return false;
        out = {v[0], v[1], v[2]};
        return eval.valid = true;
    }

    template<typename Property>
    bool result(float frameNo, RGB32& out, LottieExpression* exp)
    {
        Evaluation eval(*this, frameNo, exp);
        float v[4];
        if (!eval.numbers(v, 3, 4)) return false;
        auto channel = [](float n) { return remap255<int32_t>(std::min(1.0f, std::max(0.0f, n))); };
        out = {channel(v[0]), channel(v[1]), channel(v[2])};
        return eval.valid = true;
    }

    template<typename Property>
    bool result(float frameNo, Fill*, LottieExpression* exp)
    {
        Evaluation eval(*this, frameNo, exp);
        return false;  // Gradient results have no JS conversion.
    }

    template<typename Property>
    bool result(float frameNo, RenderPath& out, Matrix* transform, LottieModifier* modifier, LottieExpression* exp)
    {
        Evaluation eval(*this, frameNo, exp);
        auto path = static_cast<Property*>(jerry_object_get_native_ptr(eval.value, &pathTag));
        if (!path) return false;
        (*path)(frameNo, out, transform, nullptr, modifier);
        return eval.valid = true;
    }

    bool result(float frameNo, TextDocument& doc, LottieExpression* exp)
    {
        Evaluation eval(*this, frameNo, exp);
        if (!jerry_value_is_string(eval.value)) return false;
        auto len = jerry_string_length(eval.value) * 3;
        doc.text = tvg::realloc<char>(doc.text, len + 1);
        auto written = jerry_string_to_buffer(eval.value, JERRY_ENCODING_UTF8, (jerry_char_t*)doc.text, len);
        doc.text[written] = '\0';
        return eval.valid = true;
    }

    static const jerry_object_native_info_t pathTag;

private:
    LottieExpressions();
    ~LottieExpressions() = default;

    struct Context
    {
        jerry_value_t global;
        jerry_value_t comp;
        jerry_value_t thisComp;
        jerry_value_t thisLayer;
        jerry_value_t thisProperty;
    };

    struct Evaluation
    {
        Context context;
        LottieExpression* exp;
        jerry_value_t value;
        unsigned remaining = 4096;  // checks every 64 backward branches
        bool exhausted = false;
        bool valid = false;

        Evaluation(LottieExpressions& engine, float frameNo, LottieExpression* exp);
        ~Evaluation();
        bool numbers(float* out, unsigned min, unsigned max);
        static jerry_value_t halt(void* user);
    };

    jerry_value_t evaluate(Context& context, float frameNo, LottieExpression* exp);
    jerry_value_t buildGlobal(Context& context);

    void buildComp(Context& context, LottieComposition* comp, float frameNo, LottieExpression* exp);
    void buildComp(jerry_value_t context, float frameNo, LottieRootLayer* comp, LottieExpression* exp);
    void buildGlobal(Context& context, float frameNo, LottieExpression* exp);

};

#else

struct LottieExpressions
{
    static LottieExpressions* instance() { return nullptr; }
    static void retrieve(TVG_UNUSED LottieExpressions*) {}

    template<typename Property, typename NumType> bool result(TVG_UNUSED float, TVG_UNUSED NumType&, TVG_UNUSED LottieExpression*) { return false; }
    template<typename Property> bool result(TVG_UNUSED float, TVG_UNUSED Point&, LottieExpression*) { return false; }
    template<typename Property> bool result(TVG_UNUSED float, TVG_UNUSED RGB32&, TVG_UNUSED LottieExpression*) { return false; }
    template<typename Property> bool result(TVG_UNUSED float, TVG_UNUSED Fill*, TVG_UNUSED LottieExpression*) { return false; }
    template<typename Property> bool result(TVG_UNUSED float, TVG_UNUSED RenderPath&, TVG_UNUSED Matrix*, TVG_UNUSED LottieModifier*, TVG_UNUSED LottieExpression*) { return false; }
    bool result(TVG_UNUSED float, TVG_UNUSED TextDocument& doc, TVG_UNUSED LottieExpression*) { return false; }
};

#endif //THORVG_LOTTIE_EXPRESSIONS_SUPPORT

#endif //_TVG_LOTTIE_EXPRESSIONS_H_
