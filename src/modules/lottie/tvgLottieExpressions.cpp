/*
 * Copyright (c) 2024 - 2026 ThorVG project. All rights reserved.

 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */


#include "tvgMath.h"
#include "tvgCompressor.h"
#include "tvgLottieModel.h"
#include "tvgLottieExpressions.h"
#include "tvgLock.h"

#ifdef THORVG_LOTTIE_EXPRESSIONS_SUPPORT

/************************************************************************/
/* Internal Class Implementation                                        */
/************************************************************************/

enum class ExpKind : uint8_t
{
    Layer,
    Contents,
    Group,
    Transform,
    Shape,
    Property,
    Effects,
    Effect,
    CompLayer,
    ParentGetter,
    TransformGetter
};

enum class BasePolicy : uint8_t
{
    None,
    Self,
    Any
};

enum class EvalReason : uint8_t
{
    None,
    MissingMember,
    TypeMismatch,
    DependencyCycle,
    InvalidMatrix,
    ExpressionError,
    BudgetExceeded,
    Cancelled
};

struct ExpContent
{
    LottieExpression* exp;
    LottieRootLayer* root;
    float frameNo;
    size_t refCnt;
    ExpKind kind;
    uint16_t depth = 0;
    union {
        LottieObject* obj;
        LottieEffect* effect;
        LottieProperty* property;
        LottieLayer* layer;
        LottieGroup* group;
        LottieTransform* transform;
        void* data;
    };
};

struct ActiveEntry
{
    LottieComposition* comp;
    LottieProperty* property;
    float frameNo;
};

struct CacheEntry
{
    LottieComposition* comp;
    LottieProperty* property;
    float frameNo;
    uint32_t ctxHash;
    uint32_t slot;
};

static const char* _globalKeys[] = {
    "comp", "thisComp", "thisLayer", "thisProperty", "time", "index",
    "inPoint", "outPoint", "$bm_rt", "value", "valueAtTime", "velocityAtTime",
    "speedAtTime", "key", "nearestKey", "velocity", "speed", "propertyIndex",
    "numKeys", "wiggle", "temporalWiggle", "propertyGroup", "loopIn", "loopOut",
    "loopInDuration", "loopOutDuration", "content", "effect", "transform",
    "anchorPoint", "position", "scale", "rotation", "opacity", "skewAngle", "skewAxis",
    "parent", "hasParent", "active", "toComp", "fromComp", "fromCompToSurface",
    "createPath", "points", "inTangents", "outTangents", "isClosed",
    "pointOnPath", "tangentOnPath"
};
static constexpr uint32_t GLOBAL_KEY_COUNT = sizeof(_globalKeys) / sizeof(_globalKeys[0]);

struct CallState
{
    LottieExpression* exp = nullptr;
    float frameNo = 0.0f;
    uint32_t ctxHash = 0;
    EvalReason reason = EvalReason::None;
    EvalReason fatalReason = EvalReason::None;
    bool fromCache = false;
    bool active = false;
    bool exception = false;
    bool cacheable = true;
    uint32_t savedRandom = 0;
    jerry_value_t savedGlobals[GLOBAL_KEY_COUNT] = {};
};

struct LottieEvalRuntime
{
    LottieExpressions* engine;
    LottieComposition* frameComp;
    float frameNo;
    jerry_value_t global = 0;
    jerry_value_t cacheHolder = 0;
    uint32_t remaining = 4096;
    uint32_t nextSlot = 0;
    bool exhausted = false;
    tvg::Array<CallState*> calls;
    tvg::Array<ActiveEntry> active;
    tvg::Array<CacheEntry> cache;
    tvg::Array<LottiePathSet*> paths;  //LottiePathSet instances created by createPath()

    LottieEvalRuntime(LottieExpressions* engine, LottieComposition* comp, float frame);
    ~LottieEvalRuntime();

    CallState* current()
    {
        return calls.count ? calls.last() : nullptr;
    }
};

static thread_local LottieEvalRuntime* _currentRuntime = nullptr;
static thread_local uint32_t randomState = 0;

static jerry_value_t _access(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt);
static jerry_value_t _getter(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt);
static jerry_value_t _toComp(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt);
static jerry_value_t _fromComp(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt);
static jerry_value_t _effectProperty(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt);
static void _buildMath(jerry_value_t context);
static jerry_value_t _createPath(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt);

//reserved expressions specifiers
static const char* EXP_NAME = "name";
static const char* EXP_CONTENT = "content";
static const char* EXP_WIDTH = "width";
static const char* EXP_HEIGHT = "height";
static const char* EXP_CYCLE = "cycle";
static const char* EXP_PINGPONG = "pingpong";
static const char* EXP_OFFSET = "offset";
static const char* EXP_CONTINUE = "continue";
static const char* EXP_TIME = "time";
static const char* EXP_VALUE = "value";
static const char* EXP_INDEX = "index";
static const char* EXP_EFFECT = "effect";
static const char* EXP_SIZE = "size";
static const char* EXP_POSITION = "position";

static LottieExpressions* _exps = nullptr;
static uint32_t _refCnt = 0;
static Key _lockKey;

/**
 * external magic strings for the per-frame hot path (buildProperty, buildLayer, buildTransform, bm_rt).
 * magic pool: sorted by length, then lexicographically. packed in a single static blob,
 *             because 'jerry_register_magic_strings' does not copy the string data.
 * lengths/count are generated from a single list at compile time; pointers are built once at init.
 */
#define TVG_LOTTIE_MAGIC_STRING_LIST(X) \
    X("key") \
    X("comp") X("name") X("time") \
    X("index") X("layer") X("scale") X("speed") X("value") X("width") \
    X("$bm_rt") X("effect") X("height") X("parent") X("toComp") X("wiggle") \
    X("content") X("enabled") X("inPoint") X("numKeys") X("opacity") \
    X("duration") X("hasAudio") X("hasVideo") X("outPoint") X("position") X("rotation") X("thisComp") X("velocity") \
    X("hasParent") X("numLayers") X("startTime") X("thisLayer") X("timeRemap") X("transform") \
    X("nearestKey") \
    X("anchorPoint") X("audioActive") X("speedAtTime") X("valueAtTime") \
    X("thisProperty") \
    X("frameDuration") X("propertyIndex") \
    X("velocityAtTime")

#define TVG_LOTTIE_MAGIC_POOL_ENTRY(str) str
static constexpr const char _magicPool[] =
    TVG_LOTTIE_MAGIC_STRING_LIST(TVG_LOTTIE_MAGIC_POOL_ENTRY);
#undef TVG_LOTTIE_MAGIC_POOL_ENTRY

#define TVG_LOTTIE_MAGIC_LENGTH_ENTRY(str) (jerry_length_t)(sizeof(str) - 1),
static constexpr jerry_length_t _magicLengths[] = {
    TVG_LOTTIE_MAGIC_STRING_LIST(TVG_LOTTIE_MAGIC_LENGTH_ENTRY)
};
#undef TVG_LOTTIE_MAGIC_LENGTH_ENTRY

#define MAGIC_STRING_COUNT (sizeof(_magicLengths) / sizeof(_magicLengths[0]))
static const jerry_char_t* _magicStrings[MAGIC_STRING_COUNT];

#undef TVG_LOTTIE_MAGIC_STRING_LIST


static ExpContent* _expcontent(LottieExpression* exp, float frameNo, ExpKind kind, void* data, LottieRootLayer* root = nullptr)
{
    auto ret = tvg::malloc<ExpContent>(sizeof(ExpContent));
    ret->exp = exp;
    ret->root = root ? root : (exp && exp->layer ? exp->layer->precomp : nullptr);
    ret->frameNo = frameNo;
    ret->refCnt = 1;
    ret->kind = kind;
    ret->data = data;
    return ret;
}


static void contentFree(void *native_p, struct jerry_object_native_info_t *info_p)
{
    if (--static_cast<ExpContent*>(native_p)->refCnt == 0) {
        tvg::free(native_p);
    }
}


static jerry_object_native_info_t freeCb {contentFree, 0, 0};


static float _rand()
{
    randomState = randomState * 1664525u + 1013904223u;
    return float(randomState >> 8) / 16777216.0f;
}


static jerry_value_t _numValueOf(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto value = jerry_object_get_index(info->this_value, 0);
    if (jerry_value_is_number(value)) return value;
    jerry_value_free(value);
    return jerry_number(NAN);
}


static jerry_value_t _numToString(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto value = jerry_object_get_index(info->this_value, 0);
    auto number = jerry_value_is_number(value) ? jerry_value_as_number(value) : NAN;
    jerry_value_free(value);
    char buf[64];
    snprintf(buf, sizeof(buf), "%.9g", number);
    return jerry_string_sz(buf);
}


static jerry_value_t _number(float value)
{
    // Keep index access for existing expressions while coercing numerically in JS operators and Math.*.
    auto obj = jerry_object();
    auto val = jerry_number(value);
    jerry_object_set_index(obj, 0, val);
    jerry_object_set_sz(obj, EXP_VALUE, val);
    auto valueOf = jerry_function_external(_numValueOf);
    jerry_object_set_sz(obj, "valueOf", valueOf);
    jerry_value_free(valueOf);
    auto toString = jerry_function_external(_numToString);
    jerry_object_set_sz(obj, "toString", toString);
    jerry_value_free(toString);
    jerry_value_free(val);
    return obj;
}


static jerry_value_t _point2d(const Point& pt)
{
    auto obj = jerry_object();
    auto v1 = jerry_number(pt.x);
    auto v2 = jerry_number(pt.y);
    jerry_object_set_index(obj, 0, v1);
    jerry_object_set_index(obj, 1, v2);
    jerry_value_free(v1);
    jerry_value_free(v2);
    return obj;
}


static jerry_value_t _point3d(const Point3& pt)
{
    auto obj = jerry_object();
    auto v1 = jerry_number(pt.x);
    auto v2 = jerry_number(pt.y);
    auto v3 = jerry_number(pt.z);
    jerry_object_set_index(obj, 0, v1);
    jerry_object_set_index(obj, 1, v2);
    jerry_object_set_index(obj, 2, v3);
    jerry_value_free(v1);
    jerry_value_free(v2);
    jerry_value_free(v3);
    return obj;
}


static jerry_value_t _color(RGB32 rgb)
{
    auto value = jerry_object();
    auto r = jerry_number(rgb.r / 255.0f);
    auto g = jerry_number(rgb.g / 255.0f);
    auto b = jerry_number(rgb.b / 255.0f);
    jerry_object_set_index(value, 0, r);
    jerry_object_set_index(value, 1, g);
    jerry_object_set_index(value, 2, b);
    jerry_value_free(r);
    jerry_value_free(g);
    jerry_value_free(b);
    return value;
}


static bool _readVector(jerry_value_t obj, float* out, int& dim)
{
    if (jerry_value_is_number(obj)) {
        out[0] = jerry_value_as_number(obj);
        out[1] = out[2] = 0.0f;
        dim = 1;
        return true;
    }
    if (!jerry_value_is_object(obj)) return false;
    dim = 0;
    for (int i = 0; i < 3; ++i) {
        auto item = jerry_object_get_index(obj, i);
        if (jerry_value_is_undefined(item)) {
            jerry_value_free(item);
            break;
        }
        if (!jerry_value_is_number(item)) {
            jerry_value_free(item);
            return false;
        }
        out[i] = jerry_value_as_number(item);
        ++dim;
        jerry_value_free(item);
    }
    return dim > 0;
}


// return true if the number is 1d otherwise 2d, return false
static bool _number(jerry_value_t obj, Point& out)
{
    if (jerry_value_is_number(obj)) {
        out.x = jerry_value_as_number(obj);
        return true;
    }
    if (!jerry_value_is_object(obj)) {
        out = {0.0f, 0.0f};
        return true;
    }

    // 1d or 2d object
    auto v1 = jerry_object_get_index(obj, 0);
    auto v2 = jerry_object_get_index(obj, 1);

    out.x = jerry_value_is_number(v1) ? jerry_value_as_number(v1) : NAN;
    jerry_value_free(v1);

    if (jerry_value_is_undefined(v2)) {
        jerry_value_free(v2);
        return true;
    }
    out.y = jerry_value_is_number(v2) ? jerry_value_as_number(v2) : NAN;
    jerry_value_free(v2);

    return false;
}


static float _number(jerry_value_t obj)
{
    if (jerry_value_is_number(obj)) return jerry_value_as_number(obj);
    if (!jerry_value_is_object(obj)) return 0.0f;

    auto val = jerry_object_get_index(obj, 0);
    auto ret = jerry_value_is_number(val) ? jerry_value_as_number(val) : NAN;
    jerry_value_free(val);
    return ret;
}


static Point _pointFromValue(jerry_value_t obj, int depth)
{
    if (jerry_value_is_number(obj)) return {jerry_value_as_number(obj), 0.0f};
    if (!jerry_value_is_object(obj)) return {0.0f, 0.0f};
    auto v1 = jerry_object_get_index(obj, 0);
    auto v2 = jerry_object_get_index(obj, 1);
    if (jerry_value_is_undefined(v1) && jerry_value_is_undefined(v2) && depth < 2) {
        jerry_value_free(v1);
        jerry_value_free(v2);
        //property objects expose their value through .value (thisProperty / value wrappers)
        auto val = jerry_object_get_sz(obj, "value");
        if (jerry_value_is_object(val) || jerry_value_is_number(val)) {
            auto pt = _pointFromValue(val, depth + 1);
            jerry_value_free(val);
            return pt;
        }
        jerry_value_free(val);
        auto x = jerry_object_get_sz(obj, "x");
        auto y = jerry_object_get_sz(obj, "y");
        if (jerry_value_is_number(x) && jerry_value_is_number(y)) {
            Point pt = {jerry_value_as_number(x), jerry_value_as_number(y)};
            jerry_value_free(x);
            jerry_value_free(y);
            return pt;
        }
        jerry_value_free(x);
        jerry_value_free(y);
        return {NAN, NAN};
    }
    Point pt = {jerry_value_is_number(v1) ? jerry_value_as_number(v1) : NAN,
                jerry_value_is_number(v2) ? jerry_value_as_number(v2) : NAN};
    jerry_value_free(v1);
    jerry_value_free(v2);
    return pt;
}


static Point _point2d(jerry_value_t obj)
{
    return _pointFromValue(obj, 0);
}


static RGB32 _color(jerry_value_t obj)
{
    if (!jerry_value_is_object(obj)) return {};
    RGB32 out;
    auto r = jerry_object_get_index(obj, 0);
    auto g = jerry_object_get_index(obj, 1);
    auto b = jerry_object_get_index(obj, 2);
    out = {
      remap255<int32_t>(jerry_value_as_number(r)),
      remap255<int32_t>(jerry_value_as_number(g)),
      remap255<int32_t>(jerry_value_as_number(b))
    };
    jerry_value_free(r);
    jerry_value_free(g);
    jerry_value_free(b);
    return out;
}


static char* _name(jerry_value_t args)
{
    auto arg0 = jerry_value_to_string(args);
    auto len = jerry_string_length(arg0) * 3;
    auto name = tvg::malloc<jerry_char_t>(len + 1);
    len = jerry_string_to_buffer(arg0, JERRY_ENCODING_UTF8, name, len);
    name[len] = '\0';
    jerry_value_free(arg0);
    return (char*) name;
}


static jerry_value_t _point(const Point& v)
{
    auto obj = _point2d(v);
    jerry_object_set_sz(obj, EXP_VALUE, obj);
    return obj;
}


static void _setNumber(jerry_value_t obj, const char* key, float value)
{
    auto val = jerry_number(value);
    jerry_object_set_sz(obj, key, val);
    jerry_value_free(val);
}


static void _setBool(jerry_value_t obj, const char* key, bool value)
{
    auto val = jerry_boolean(value);
    jerry_object_set_sz(obj, key, val);
    jerry_value_free(val);
}


static void _setString(jerry_value_t obj, const char* key, const char* value)
{
    auto val = jerry_string_sz(value ? value : "");
    jerry_object_set_sz(obj, key, val);
    jerry_value_free(val);
}


static void _setValue(jerry_value_t obj, const char* key, jerry_value_t value)
{
    jerry_object_set_sz(obj, key, value);
}


static jerry_value_t _method(jerry_external_handler_t handler, ExpContent* data)
{
    auto fn = jerry_function_external(handler);
    jerry_object_set_native_ptr(fn, &freeCb, data);
    return fn;
}


static void _setMethod(jerry_value_t obj, const char* key, jerry_external_handler_t handler, ExpContent* data)
{
    auto fn = _method(handler, data);
    jerry_object_set_sz(obj, key, fn);
    jerry_value_free(fn);
}


static void _addGetter(jerry_value_t descs, const char* key, jerry_external_handler_t handler, ExpContent* data)
{
    auto desc = jerry_object();
    auto fn = jerry_function_external(handler);
    jerry_object_set_native_ptr(fn, &freeCb, data);
    jerry_object_set_sz(desc, "get", fn);
    jerry_object_set_sz(descs, key, desc);
    jerry_value_free(fn);
    jerry_value_free(desc);
}


static void _applyGetters(LottieEvalRuntime* rt, jerry_value_t obj, jerry_value_t descs)
{
    static const char code[] = "(function(){Object.defineProperties(__tvgBatchObj,__tvgBatchDesc);})()";
    auto objValue = jerry_object_set_sz(rt->global, "__tvgBatchObj", obj);
    jerry_value_free(objValue);
    auto descValue = jerry_object_set_sz(rt->global, "__tvgBatchDesc", descs);
    jerry_value_free(descValue);
    auto result = jerry_eval((const jerry_char_t*)code, sizeof(code) - 1, JERRY_PARSE_NO_OPTS);
    jerry_value_free(result);
    auto undef = jerry_undefined();
    jerry_object_set_sz(rt->global, "__tvgBatchObj", undef);
    jerry_object_set_sz(rt->global, "__tvgBatchDesc", undef);
}


static jerry_value_t _baseValue(float frameNo, LottieProperty* property)
{
    if (!property) return jerry_undefined();
    switch (property->type) {
        case LottieProperty::Type::Integer: return _number((float)(*static_cast<LottieInteger*>(property))(frameNo));
        case LottieProperty::Type::Float: return _number((*static_cast<LottieFloat*>(property))(frameNo));
        case LottieProperty::Type::Scalar: return _point((*static_cast<LottieScalar*>(property))(frameNo));
        case LottieProperty::Type::Vector: return _point((*static_cast<LottieVector*>(property))(frameNo));
        case LottieProperty::Type::PathSet: {
            auto obj = jerry_object();
            jerry_object_set_native_ptr(obj, &LottieExpressions::pathTag, property);
            return obj;
        }
        case LottieProperty::Type::Color: return _color((*static_cast<LottieColor*>(property))(frameNo));
        case LottieProperty::Type::Opacity: return jerry_number((*static_cast<LottieOpacity*>(property))(frameNo) / 2.55f);
        case LottieProperty::Type::TextDoc: {
            const auto& doc = (*static_cast<LottieTextDoc*>(property))(frameNo);
            return doc.text ? jerry_string_sz(doc.text) : jerry_string_sz("");
        }
        case LottieProperty::Type::Scalar3: return _point3d((*static_cast<LottieScalar3*>(property))(frameNo));
        default: TVGERR("LOTTIE", "Non supported type for value? = %d", (int) property->type);
    }
    return jerry_undefined();
}


static jerry_value_t _buildLayerObject(LottieEvalRuntime* rt, float frameNo, LottieLayer* layer, LottieRootLayer* root, LottieExpression* exp, int depth = 0);
static jerry_value_t _buildGroupObject(LottieEvalRuntime* rt, float frameNo, LottieGroup* group, LottieExpression* exp);
static jerry_value_t _buildContentsObject(LottieEvalRuntime* rt, float frameNo, LottieGroup* group, LottieExpression* exp);
static jerry_value_t _buildTransformObject(LottieEvalRuntime* rt, float frameNo, LottieTransform* transform, LottieExpression* exp, bool dynamic = true);
static jerry_value_t _buildObject(LottieEvalRuntime* rt, float frameNo, LottieObject* obj, LottieExpression* exp);
static jerry_value_t _buildEffectsObject(LottieEvalRuntime* rt, float frameNo, LottieLayer* layer, LottieExpression* exp);
static jerry_value_t _buildEffectObject(LottieEvalRuntime* rt, float frameNo, LottieEffect* effect, LottieExpression* exp);
static jerry_value_t _buildThisProperty(LottieEvalRuntime* rt, float frameNo, LottieExpression* exp);
static jerry_value_t _buildPropertyValue(LottieEvalRuntime* rt, float frameNo, LottieProperty* property, LottieExpression* exp, BasePolicy policy);
static void _buildPropertyBindings(LottieEvalRuntime* rt, jerry_value_t target, float frameNo, LottieExpression* exp);
static void _populateTransformFields(LottieEvalRuntime* rt, jerry_value_t target, float frameNo, LottieTransform* transform, LottieExpression* exp, BasePolicy policy, bool dynamic = true);
static jerry_value_t _pathObject(float frameNo, LottieProperty* property, LottieExpression* exp);
static void _attachPathMethods(jerry_value_t obj, float frameNo, LottieExpression* exp, LottieProperty* property);


static bool _isActive(LottieEvalRuntime* rt, LottieComposition* comp, LottieProperty* prop, float frameNo)
{
    for (uint32_t i = 0; i < rt->active.count; ++i) {
        auto& entry = rt->active[i];
        if (entry.comp == comp && entry.property == prop && entry.frameNo == frameNo) return true;
    }
    return false;
}


static uint32_t _contextHash(LottieEvalRuntime* rt, LottieExpression* exp, float frameNo)
{
    uint64_t tokens[64];
    uint32_t count = 0;
    for (uint32_t i = 0; i < rt->active.count; ++i) {
        auto& entry = rt->active[i];
        if (entry.comp == exp->comp && entry.property == exp->property && entry.frameNo == frameNo) continue;
        if (!entry.property || !entry.property->owner || entry.property->owner->type != LottieObject::Transform) continue;
        uint32_t bits;
        memcpy(&bits, &entry.frameNo, sizeof(bits));
        uint64_t token = reinterpret_cast<uint64_t>(entry.property);
        token ^= (uint64_t(bits) << 32) | uint32_t(reinterpret_cast<uintptr_t>(entry.comp));
        if (count < 64) {
            uint32_t at = count++;
            while (at > 0 && tokens[at - 1] > token) {
                tokens[at] = tokens[at - 1];
                --at;
            }
            tokens[at] = token;
        }
    }
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < count; ++i) {
        hash = (hash ^ uint32_t(tokens[i])) * 16777619u;
        hash = (hash ^ uint32_t(tokens[i] >> 32)) * 16777619u;
    }
    return hash;
}


static bool _cacheFind(LottieEvalRuntime* rt, LottieComposition* comp, LottieProperty* prop, float frameNo, uint32_t ctxHash, uint32_t& slot)
{
    for (uint32_t i = 0; i < rt->cache.count; ++i) {
        auto& entry = rt->cache[i];
        if (entry.comp == comp && entry.property == prop && entry.frameNo == frameNo && entry.ctxHash == ctxHash) {
            slot = entry.slot;
            return true;
        }
    }
    return false;
}


static jerry_value_t _evaluateExpression(LottieEvalRuntime* rt, float frameNo, LottieExpression* exp);


static jerry_value_t _propertyValue(LottieEvalRuntime* rt, float frameNo, LottieProperty* property, LottieExpression* exp, BasePolicy policy)
{
    if (!property) return jerry_undefined();
    auto call = rt->current();
    auto comp = property->exp ? property->exp->comp : (exp ? exp->comp : nullptr);
    if (property->exp) {
        if (_isActive(rt, comp, property, frameNo)) {
            bool allow = policy == BasePolicy::Any ||
                         (policy == BasePolicy::Self && call && call->exp && call->exp->property == property && call->frameNo == frameNo);
            if (allow) {
                return _baseValue(frameNo, property);
            }
            if (call && call->fatalReason == EvalReason::None) call->fatalReason = EvalReason::DependencyCycle;
            return jerry_undefined();
        }
        LottieExpressions::Evaluation eval(*rt->engine, frameNo, property->exp);
        auto inner = static_cast<CallState*>(eval.state);
        if ((inner && (inner->fatalReason != EvalReason::None || inner->exception)) || (rt->exhausted)) {
            if (inner && inner->fatalReason != EvalReason::None && call && call->fatalReason == EvalReason::None) {
                call->fatalReason = inner->fatalReason;
            }
            return eval.take();
        }
        eval.accept();
        return eval.take();
    }
    return _baseValue(frameNo, property);
}


static jerry_value_t _getter(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    if (!data || !_currentRuntime) return jerry_undefined();
    auto rt = _currentRuntime;
    if (data->kind == ExpKind::Property) {
        return _propertyValue(rt, data->frameNo, data->property, data->exp, BasePolicy::Any);
    }
    if (data->kind == ExpKind::TransformGetter) {
        auto transform = static_cast<LottieTransform*>(data->data);
        return transform ? _buildTransformObject(rt, data->frameNo, transform, data->exp) : jerry_undefined();
    }
    if (data->kind == ExpKind::ParentGetter) {
        auto layer = data->layer;
        if (!layer || !layer->parent || data->depth >= 64) return jerry_undefined();
        return _buildLayerObject(rt, data->frameNo, layer->parent, data->root, data->exp, data->depth + 1);
    }
    return jerry_undefined();
}


static bool _matchName(const char* value, const char* name)
{
    return value && name && !strcmp(value, name);
}


static bool _objectNameMatches(LottieObject* obj, const char* name)
{
    return obj && (_matchName(obj->name, name) || _matchName(obj->matchName, name));
}


static LottieLayer* _layerByName(LottieRootLayer* root, const char* name)
{
    if (!root || !name) return nullptr;
    for (auto& p : root->children) {
        if (p->type != LottieObject::Layer) continue;
        auto layer = static_cast<LottieLayer*>(p);
        if (_matchName(layer->name, name) || _matchName(layer->matchName, name)) return layer;
    }
    return nullptr;
}


static LottieLayer* _layerByIndex(LottieRootLayer* root, int index)
{
    if (!root) return nullptr;
    for (auto& p : root->children) {
        if (p->type != LottieObject::Layer) continue;
        auto layer = static_cast<LottieLayer*>(p);
        if (layer->ix == index) return layer;
    }
    return nullptr;
}


static LottieObject* _contentByName(LottieGroup* group, const char* name, bool recursive)
{
    if (!group || !name) return nullptr;
    if (_objectNameMatches(group, name)) return group;

    // The parser records original sibling order; trimpath preparation could have reordered children.
    uint32_t count = group->children.count;
    for (uint32_t order = 1; order <= count; ++order) {
        for (uint32_t i = 0; i < count; ++i) {
            auto child = group->children[i];
            if (child->order != (int32_t)order) continue;
            if (_objectNameMatches(child, name)) return child;
            break;
        }
    }
    if (!recursive) return nullptr;

    for (uint32_t order = 1; order <= count; ++order) {
        for (uint32_t i = 0; i < count; ++i) {
            auto child = group->children[i];
            if (child->order != (int32_t)order) continue;
            if (child->type == LottieObject::Group || child->type == LottieObject::Layer) {
                if (auto ret = _contentByName(static_cast<LottieGroup*>(child), name, true)) return ret;
            }
            break;
        }
    }
    return nullptr;
}


static LottieObject* _contentByOrder(LottieGroup* group, int index)
{
    if (!group || index <= 0) return nullptr;
    int rank = 0;
    uint32_t count = group->children.count;
    for (uint32_t order = 1; order <= count; ++order) {
        for (uint32_t i = 0; i < count; ++i) {
            auto child = group->children[i];
            if (child->order != (int32_t)order) continue;
            if (child->type == LottieObject::Transform) break;
            if (++rank == index) return child;
            break;
        }
    }
    return nullptr;
}


static LottieTransform* _groupTransform(LottieGroup* group)
{
    if (!group) return nullptr;
    for (auto& p : group->children) {
        if (p->type == LottieObject::Transform) return static_cast<LottieTransform*>(p);
    }
    return nullptr;
}


static bool _propNames(LottieObject* owner, LottieProperty* prop, const char*& display, const char*& match)
{
    if (!owner || !prop) return false;
    auto set = [&](LottieProperty* candidate, const char* d, const char* m) {
        if (candidate == prop) {
            display = d;
            match = m;
            return true;
        }
        return false;
    };
    switch (owner->type) {
        case LottieObject::Transform: {
            auto t = static_cast<LottieTransform*>(owner);
            if (set(&t->anchor, "Anchor Point", "ADBE Anchor Point")) return true;
            if (set(&t->position, "Position", "ADBE Position")) return true;
            if (set(&t->scale, "Scale", "ADBE Scale")) return true;
            if (set(&t->rotation, "Rotation", "ADBE Rotate Z")) return true;
            if (set(&t->opacity, "Opacity", "ADBE Opacity")) return true;
            if (set(&t->skewAngle, "Skew", "ADBE Skew")) return true;
            if (set(&t->skewAxis, "Skew Axis", "ADBE Skew Axis")) return true;
            if (t->coords) {
                if (set(&t->coords->x, "X Position", "ADBE Position")) return true;
                if (set(&t->coords->y, "Y Position", "ADBE Position")) return true;
            }
            if (t->ddd) {
                if (set(&t->ddd->rx, "X Rotation", "ADBE Rotate X")) return true;
                if (set(&t->ddd->ry, "Y Rotation", "ADBE Rotate Y")) return true;
                if (set(&t->ddd->orient, "Orientation", "ADBE Orientation")) return true;
            }
            return false;
        }
        case LottieObject::Polystar: {
            auto s = static_cast<LottiePolyStar*>(owner);
            if (set(&s->position, "Position", "ADBE Vector Position")) return true;
            if (set(&s->innerRadius, "Inner Radius", "ADBE Vector Polystar Inner Radius")) return true;
            if (set(&s->outerRadius, "Outer Radius", "ADBE Vector Polystar Outer Radius")) return true;
            if (set(&s->innerRoundness, "Inner Roundness", "ADBE Vector Polystar Inner Roundness")) return true;
            if (set(&s->outerRoundness, "Outer Roundness", "ADBE Vector Polystar Outer Roundness")) return true;
            if (set(&s->rotation, "Rotation", "ADBE Vector Rotation")) return true;
            if (set(&s->ptsCnt, "Points", "ADBE Vector Polystar Points")) return true;
            return false;
        }
        case LottieObject::Trimpath: {
            auto t = static_cast<LottieTrimpath*>(owner);
            if (set(&t->start, "Start", "ADBE Vector Trim Start")) return true;
            if (set(&t->end, "End", "ADBE Vector Trim End")) return true;
            if (set(&t->offset, "Offset", "ADBE Vector Trim Offset")) return true;
            return false;
        }
        case LottieObject::Rect: {
            auto r = static_cast<LottieRect*>(owner);
            if (set(&r->position, "Position", "ADBE Vector Position")) return true;
            if (set(&r->size, "Size", "ADBE Vector Rect Size")) return true;
            if (set(&r->radius, "Roundness", "ADBE Vector Rect Roundness")) return true;
            return false;
        }
        case LottieObject::Ellipse: {
            auto e = static_cast<LottieEllipse*>(owner);
            if (set(&e->position, "Position", "ADBE Vector Position")) return true;
            if (set(&e->size, "Size", "ADBE Vector Ellipse Size")) return true;
            return false;
        }
        case LottieObject::Path:
            return set(&static_cast<LottiePath*>(owner)->pathset, "Path", "ADBE Vector Shape");
        case LottieObject::SolidFill: {
            auto f = static_cast<LottieSolidFill*>(owner);
            if (set(&f->color, "Color", "ADBE Vector Fill Color")) return true;
            if (set(&f->opacity, "Opacity", "ADBE Vector Fill Opacity")) return true;
            return false;
        }
        case LottieObject::SolidStroke: {
            auto s = static_cast<LottieSolidStroke*>(owner);
            if (set(&s->color, "Color", "ADBE Vector Stroke Color")) return true;
            if (set(&s->opacity, "Opacity", "ADBE Vector Stroke Opacity")) return true;
            if (set(&s->width, "Stroke Width", "ADBE Vector Stroke Line Width")) return true;
            return false;
        }
        case LottieObject::GradientFill: {
            auto g = static_cast<LottieGradientFill*>(owner);
            if (set(&g->start, "Start Point", "ADBE Vector Grad Start Point")) return true;
            if (set(&g->end, "End Point", "ADBE Vector Grad End Point")) return true;
            if (set(&g->height, "Highlight Length", "ADBE Vector Grad Highlight Length")) return true;
            if (set(&g->angle, "Highlight Angle", "ADBE Vector Grad Highlight Angle")) return true;
            if (set(&g->opacity, "Opacity", "ADBE Vector Grad Opacity")) return true;
            return false;
        }
        case LottieObject::GradientStroke: {
            auto g = static_cast<LottieGradientStroke*>(owner);
            if (set(&g->start, "Start Point", "ADBE Vector Grad Start Point")) return true;
            if (set(&g->end, "End Point", "ADBE Vector Grad End Point")) return true;
            if (set(&g->height, "Highlight Length", "ADBE Vector Grad Highlight Length")) return true;
            if (set(&g->angle, "Highlight Angle", "ADBE Vector Grad Highlight Angle")) return true;
            if (set(&g->opacity, "Opacity", "ADBE Vector Grad Opacity")) return true;
            if (set(&g->width, "Stroke Width", "ADBE Vector Stroke Line Width")) return true;
            return false;
        }
        default: return false;
    }
}


static LottieProperty* _propertyByName(LottieObject* owner, const char* name)
{
    if (!owner || !name) return nullptr;
    for (uint16_t ix = 1; ix < 64; ++ix) {
        auto prop = owner->property(ix);
        if (!prop) continue;
        const char* display = nullptr;
        const char* match = nullptr;
        if (_propNames(owner, prop, display, match) && (_matchName(display, name) || _matchName(match, name))) return prop;
    }
    return nullptr;
}


static LottieObject* _matchNameObject(LottieObject* owner, const char* name)
{
    if (!owner) return nullptr;
    if (_matchName(name, "ADBE Vector Transform Group") || _matchName(name, "Transform")) {
        if (owner->type == LottieObject::Group || owner->type == LottieObject::Layer) {
            return _groupTransform(static_cast<LottieGroup*>(owner));
        }
    }
    return nullptr;
}


static jerry_value_t _makeAccessObject(LottieEvalRuntime* rt, float frameNo, LottieExpression* exp, ExpKind kind, void* data, LottieRootLayer* root = nullptr)
{
    auto fn = jerry_function_external(_access);
    auto content = _expcontent(exp, frameNo, kind, data, root);
    jerry_object_set_native_ptr(fn, &freeCb, content);
    return fn;
}


static void _populateTransformFields(LottieEvalRuntime* rt, jerry_value_t target, float frameNo, LottieTransform* transform, LottieExpression* exp, BasePolicy policy, bool dynamic)
{
    if (!transform) return;
    // Eager property population must never turn an outer transform dependency into
    // a false cycle; matrices use the pre-expression base of active properties.
    policy = BasePolicy::Any;
    auto value = [&](LottieProperty* prop) {
        return dynamic ? _propertyValue(rt, frameNo, prop, exp, policy) : _baseValue(frameNo, prop);
    };
    auto anchor = value(&transform->anchor);
    jerry_object_set_sz(target, "anchorPoint", anchor);
    jerry_value_free(anchor);

    auto position = value(&transform->position);
    jerry_object_set_sz(target, EXP_POSITION, position);
    jerry_value_free(position);

    auto scale = value(&transform->scale);
    jerry_object_set_sz(target, "scale", scale);
    jerry_value_free(scale);

    auto rotation = value(&transform->rotation);
    jerry_object_set_sz(target, "rotation", rotation);
    jerry_value_free(rotation);

    auto opacity = value(&transform->opacity);
    jerry_object_set_sz(target, "opacity", opacity);
    jerry_value_free(opacity);

    if (transform->skewAngle.ix || transform->skewAngle.frames) {
        auto skew = value(&transform->skewAngle);
        jerry_object_set_sz(target, "skewAngle", skew);
        jerry_value_free(skew);
    }
    if (transform->skewAxis.ix || transform->skewAxis.frames) {
        auto axis = value(&transform->skewAxis);
        jerry_object_set_sz(target, "skewAxis", axis);
        jerry_value_free(axis);
    }
}


static jerry_value_t _buildTransformObject(LottieEvalRuntime* rt, float frameNo, LottieTransform* transform, LottieExpression* exp, bool dynamic)
{
    if (!transform) return jerry_undefined();
    auto obj = _makeAccessObject(rt, frameNo, exp, ExpKind::Transform, transform);
    auto name = transform->name ? transform->name : "Transform";
    _setString(obj, "_name", name);
    _setNumber(obj, "propertyIndex", 3.0f);
    jerry_object_set_sz(obj, EXP_CONTENT, obj);
    auto descs = jerry_object();
    auto add = [&](const char* key, LottieProperty* prop) {
        if (prop) _addGetter(descs, key, _getter, _expcontent(exp, frameNo, ExpKind::Property, prop));
    };
    add("anchorPoint", &transform->anchor);
    add(EXP_POSITION, &transform->position);
    add("scale", &transform->scale);
    add("rotation", &transform->rotation);
    add("opacity", &transform->opacity);
    add("skewAngle", &transform->skewAngle);
    add("skewAxis", &transform->skewAxis);
    _applyGetters(rt, obj, descs);
    jerry_value_free(descs);
    return obj;
}


static jerry_value_t _buildGroupObject(LottieEvalRuntime* rt, float frameNo, LottieGroup* group, LottieExpression* exp)
{
    auto obj = _makeAccessObject(rt, frameNo, exp, ExpKind::Group, group);
    _setString(obj, "_name", group->name ? group->name : "");
    if (group->matchName) _setString(obj, "matchName", group->matchName);
    _setNumber(obj, "propertyIndex", (float)group->propertyIndex);
    jerry_object_set_sz(obj, EXP_CONTENT, obj);
    auto transform = _groupTransform(group);
    if (transform) {
        auto descs = jerry_object();
        _addGetter(descs, "transform", _getter, _expcontent(exp, frameNo, ExpKind::TransformGetter, transform));
        _applyGetters(rt, obj, descs);
        jerry_value_free(descs);
    }
    return obj;
}


static jerry_value_t _buildContentsObject(LottieEvalRuntime* rt, float frameNo, LottieGroup* group, LottieExpression* exp)
{
    auto obj = _makeAccessObject(rt, frameNo, exp, ExpKind::Contents, group);
    _setNumber(obj, "propertyIndex", 2.0f);
    _setString(obj, "_name", "Contents");
    jerry_object_set_sz(obj, EXP_CONTENT, obj);
    return obj;
}


static jerry_value_t _buildShapeObject(LottieEvalRuntime* rt, float frameNo, LottieObject* object, LottieExpression* exp)
{
    if (object->type == LottieObject::Path) {
        auto path = static_cast<LottiePath*>(object);
        auto obj = _pathObject(frameNo, &path->pathset, exp);
        jerry_object_set_sz(obj, "path", obj);
        if (path->name) _setString(obj, "_name", path->name);
        return obj;
    }

    auto obj = _makeAccessObject(rt, frameNo, exp, ExpKind::Shape, object);
    _setString(obj, "_name", object->name ? object->name : "");
    if (object->matchName) _setString(obj, "matchName", object->matchName);
    _setNumber(obj, "propertyIndex", (float)object->propertyIndex);
    jerry_object_set_sz(obj, EXP_CONTENT, obj);

    auto descs = jerry_object();
    auto setProp = [&](const char* key, LottieProperty* prop) {
        if (!prop) return;
        _addGetter(descs, key, _getter, _expcontent(exp, frameNo, ExpKind::Property, prop));
    };

    switch (object->type) {
        case LottieObject::Polystar: {
            auto star = static_cast<LottiePolyStar*>(object);
            setProp(EXP_POSITION, &star->position);
            setProp("innerRadius", &star->innerRadius);
            setProp("outerRadius", &star->outerRadius);
            setProp("innerRoundness", &star->innerRoundness);
            setProp("outerRoundness", &star->outerRoundness);
            setProp("rotation", &star->rotation);
            setProp("points", &star->ptsCnt);
            break;
        }
        case LottieObject::Rect: {
            auto rect = static_cast<LottieRect*>(object);
            setProp(EXP_SIZE, &rect->size);
            setProp(EXP_POSITION, &rect->position);
            setProp("roundness", &rect->radius);
            break;
        }
        case LottieObject::Ellipse: {
            auto ellipse = static_cast<LottieEllipse*>(object);
            setProp(EXP_SIZE, &ellipse->size);
            setProp(EXP_POSITION, &ellipse->position);
            break;
        }
        case LottieObject::Trimpath: {
            auto trim = static_cast<LottieTrimpath*>(object);
            setProp("start", &trim->start);
            setProp("end", &trim->end);
            setProp(EXP_OFFSET, &trim->offset);
            break;
        }
        case LottieObject::SolidFill: {
            auto fill = static_cast<LottieSolidFill*>(object);
            setProp("color", &fill->color);
            setProp("opacity", &fill->opacity);
            break;
        }
        case LottieObject::SolidStroke: {
            auto stroke = static_cast<LottieSolidStroke*>(object);
            setProp("color", &stroke->color);
            setProp("opacity", &stroke->opacity);
            setProp("strokeWidth", &stroke->width);
            break;
        }
        default: break;
    }
    _applyGetters(rt, obj, descs);
    jerry_value_free(descs);
    return obj;
}


static jerry_value_t _buildObject(LottieEvalRuntime* rt, float frameNo, LottieObject* object, LottieExpression* exp)
{
    if (!object) return jerry_undefined();
    if (object->type == LottieObject::Layer) return _buildLayerObject(rt, frameNo, static_cast<LottieLayer*>(object), static_cast<LottieLayer*>(object)->precomp, exp);
    if (object->type == LottieObject::Group) return _buildGroupObject(rt, frameNo, static_cast<LottieGroup*>(object), exp);
    if (object->type == LottieObject::Transform) return _buildTransformObject(rt, frameNo, static_cast<LottieTransform*>(object), exp);
    return _buildShapeObject(rt, frameNo, object, exp);
}


static jerry_value_t _buildEffectsObject(LottieEvalRuntime* rt, float frameNo, LottieLayer* layer, LottieExpression* exp)
{
    auto obj = _makeAccessObject(rt, frameNo, exp, ExpKind::Effects, layer);
    _setNumber(obj, "numProperties", (float)layer->effects.count);
    return obj;
}


static jerry_value_t _buildEffectObject(LottieEvalRuntime* rt, float frameNo, LottieEffect* effect, LottieExpression* exp)
{
    auto obj = _makeAccessObject(rt, frameNo, exp, ExpKind::Effect, effect);
    if (effect->name) _setString(obj, "_name", effect->name);
    if (effect->matchName) _setString(obj, "matchName", effect->matchName);
    _setNumber(obj, "propertyIndex", (float)effect->ix);
    return obj;
}


static jerry_value_t _buildLayerObject(LottieEvalRuntime* rt, float frameNo, LottieLayer* layer, LottieRootLayer* root, LottieExpression* exp, int depth)
{
    auto obj = _makeAccessObject(rt, frameNo, exp, ExpKind::Layer, layer, root);
    _setString(obj, "_name", layer->name ? layer->name : "");
    if (layer->matchName) _setString(obj, "matchName", layer->matchName);
    _setNumber(obj, EXP_WIDTH, layer->w);
    _setNumber(obj, EXP_HEIGHT, layer->h);
    _setNumber(obj, EXP_INDEX, layer->ix);
    _setNumber(obj, "propertyIndex", (float)layer->ix);
    _setNumber(obj, "inPoint", layer->inPoint / exp->comp->frameRate);
    _setNumber(obj, "outPoint", layer->outPoint / exp->comp->frameRate);
    _setNumber(obj, "startTime", exp->comp->timeAtFrame(layer->startFrame));
    _setBool(obj, "hasVideo", false);
    _setBool(obj, "hasAudio", false);
    _setBool(obj, "enabled", !layer->hidden);
    _setBool(obj, "audioActive", false);
    _setBool(obj, "hasParent", layer->parent != nullptr);
    _setBool(obj, "active", frameNo >= layer->inPoint && frameNo < layer->outPoint);

    auto descs = jerry_object();
    if (layer->transform) {
        auto add = [&](const char* key, LottieProperty* prop) {
            if (prop) _addGetter(descs, key, _getter, _expcontent(exp, frameNo, ExpKind::Property, prop));
        };
        add("anchorPoint", &layer->transform->anchor);
        add(EXP_POSITION, &layer->transform->position);
        add("scale", &layer->transform->scale);
        add("rotation", &layer->transform->rotation);
        add("opacity", &layer->transform->opacity);
        add("skewAngle", &layer->transform->skewAngle);
        add("skewAxis", &layer->transform->skewAxis);
        _addGetter(descs, "transform", _getter, _expcontent(exp, frameNo, ExpKind::TransformGetter, layer->transform));
    }
    if (layer->parent) {
        auto parentData = _expcontent(exp, frameNo, ExpKind::ParentGetter, layer, root);
        parentData->depth = uint16_t(depth);
        _addGetter(descs, "parent", _getter, parentData);
    }
    _applyGetters(rt, obj, descs);
    jerry_value_free(descs);

    auto data = _expcontent(exp, frameNo, ExpKind::Layer, layer, root);
    auto toComp = jerry_function_external(_toComp);
    jerry_object_set_native_ptr(toComp, &freeCb, data);
    jerry_object_set_sz(obj, "toComp", toComp);
    jerry_value_free(toComp);

    auto fromComp = jerry_function_external(_fromComp);
    jerry_object_set_native_ptr(fromComp, &freeCb, _expcontent(exp, frameNo, ExpKind::Layer, layer, root));
    jerry_object_set_sz(obj, "fromComp", fromComp);
    jerry_value_free(fromComp);

    auto fromCompToSurface = jerry_function_external(_fromComp);
    jerry_object_set_native_ptr(fromCompToSurface, &freeCb, _expcontent(exp, frameNo, ExpKind::Layer, layer, root));
    jerry_object_set_sz(obj, "fromCompToSurface", fromCompToSurface);
    jerry_value_free(fromCompToSurface);

    jerry_object_set_sz(obj, EXP_CONTENT, obj);

    auto effects = _method(_access, _expcontent(exp, frameNo, ExpKind::Effects, layer, root));
    jerry_object_set_sz(obj, EXP_EFFECT, effects);
    jerry_value_free(effects);
    return obj;
}


static jerry_value_t _buildThisProperty(LottieEvalRuntime* rt, float frameNo, LottieExpression* exp)
{
    jerry_value_t obj;
    if (exp && exp->property && exp->property->type == LottieProperty::Type::PathSet) {
        //Keep the path native tag so returning thisProperty yields a path result.
        obj = _baseValue(frameNo, exp->property);
    } else {
        obj = _makeAccessObject(rt, frameNo, exp, ExpKind::Property, exp ? exp->property : nullptr);
    }
    _buildPropertyBindings(rt, obj, frameNo, exp);
    const char* display = nullptr;
    const char* match = nullptr;
    if (exp && exp->property && _propNames(exp->property->owner, exp->property, display, match)) {
        _setString(obj, "_name", display);
    }
    return obj;
}


struct PathOutline
{
    tvg::Array<Point> pts;
    tvg::Array<Point> in;
    tvg::Array<Point> out;
    bool closed = false;
};


static bool _samePathPoint(const Point& a, const Point& b)
{
    return fabsf(a.x - b.x) <= 1.0e-4f && fabsf(a.y - b.y) <= 1.0e-4f;
}


static void _outlinePath(const RenderPath& path, PathOutline& outline)
{
    outline.pts.reset();
    outline.in.reset();
    outline.out.reset();
    outline.closed = false;

    if (!path.pts.count || !path.cmds.count) return;
    auto p = path.pts.data;
    auto pend = path.pts.data + path.pts.count;
    auto c = path.cmds.data;
    auto cend = path.cmds.data + path.cmds.count;
    auto add = [&](const Point& v) {
        outline.pts.push(v);
        outline.in.push({0.0f, 0.0f});
        outline.out.push({0.0f, 0.0f});
    };

    for (; c < cend; ++c) {
        switch (*c) {
            case PathCommand::MoveTo:
            case PathCommand::LineTo: {
                if (p >= pend) return;
                add(*p++);
                break;
            }
            case PathCommand::CubicTo: {
                if (p + 2 >= pend || outline.pts.empty()) return;
                auto cnt1 = *p++;
                auto cnt2 = *p++;
                auto end = *p++;
                auto cur = outline.pts.count - 1;
                outline.out[cur] = cnt1 - outline.pts[cur];
                add(end);
                auto last = outline.pts.count - 1;
                outline.in[last] = cnt2 - end;
                break;
            }
            case PathCommand::Close: {
                outline.closed = true;
                auto count = outline.pts.count;
                if (count > 1 && _samePathPoint(outline.pts.first(), outline.pts.last())) {
                    //A closed cubic returns to its first vertex: merge the duplicate and keep the closing tangents.
                    outline.in[0] = outline.in[count - 1];
                    --outline.pts.count;
                    --outline.in.count;
                    --outline.out.count;
                }
                break;
            }
        }
    }
    if (!outline.closed && outline.pts.count) {
        //Unused tangents at the open path endpoints are zero in AE.
        outline.in[0] = {0.0f, 0.0f};
        outline.out[outline.pts.count - 1] = {0.0f, 0.0f};
    }
}


static bool _pathOutline(const ExpContent* data, PathOutline& outline)
{
    if (!data || !data->property || data->property->type != LottieProperty::Type::PathSet) return false;
    auto pathset = static_cast<LottiePathSet*>(data->property);
    auto& out = RenderPath::scratch();
    (*pathset)(data->frameNo, out, nullptr, nullptr);
    _outlinePath(out, outline);
    return true;
}


static jerry_value_t _arrayObject()
{
    static const char code[] = "[]";
    return jerry_eval((const jerry_char_t*)code, sizeof(code) - 1, JERRY_PARSE_NO_OPTS);
}


static jerry_value_t _pointArray(const tvg::Array<Point>& pts)
{
    auto arr = _arrayObject();
    for (uint32_t i = 0; i < pts.count; ++i) {
        auto pt = _arrayObject();
        auto px = jerry_number(pts[i].x);
        auto py = jerry_number(pts[i].y);
        auto r0 = jerry_object_set_index(pt, 0, px);
        auto r1 = jerry_object_set_index(pt, 1, py);
        jerry_value_free(r0);
        jerry_value_free(r1);
        jerry_value_free(px);
        jerry_value_free(py);
        auto ret = jerry_object_set_index(arr, i, pt);
        jerry_value_free(ret);
        jerry_value_free(pt);
    }
    return arr;
}


static bool _truthy(jerry_value_t value)
{
    if (value == jerry_boolean(true)) return true;
    if (value == jerry_boolean(false) || value == jerry_undefined()) return false;
    if (jerry_value_is_number(value)) {
        auto n = jerry_value_as_number(value);
        return n != 0.0f && !std::isnan(n);
    }
    if (jerry_value_is_string(value)) return jerry_string_length(value) > 0;
    //null is not an object in JerryScript; everything else (objects/functions) is truthy.
    return jerry_value_is_object(value);
}


static bool _pointArg(jerry_value_t value, Point& out)
{
    if (jerry_value_is_number(value)) {
        out = {jerry_value_as_number(value), 0.0f};
        return std::isfinite(out.x);
    }
    if (!jerry_value_is_object(value)) return false;
    out = _point2d(value);
    return std::isfinite(out.x) && std::isfinite(out.y);
}


static constexpr uint32_t CREATE_PATH_MAX_POINTS = 16384;


static void _readPointList(jerry_value_t arg, tvg::Array<Point>& out)
{
    out.reset();
    if (!jerry_value_is_object(arg)) return;
    for (uint32_t i = 0; i < CREATE_PATH_MAX_POINTS; ++i) {
        auto item = jerry_object_get_index(arg, i);
        Point pt;
        auto ok = _pointArg(item, pt);
        jerry_value_free(item);
        if (!ok) break;
        out.push(pt);
    }
}


static void _readTangentList(jerry_value_t arg, uint32_t count, tvg::Array<Point>& out)
{
    out.reset();
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        Point pt = {0.0f, 0.0f};
        if (jerry_value_is_object(arg)) {
            auto item = jerry_object_get_index(arg, i);
            _pointArg(item, pt);
            jerry_value_free(item);
        }
        out.push(pt);
    }
}


static jerry_value_t _pathPoints(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    PathOutline outline;
    if (!_pathOutline(data, outline)) return _arrayObject();
    return _pointArray(outline.pts);
}


static jerry_value_t _pathInTangents(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    PathOutline outline;
    if (!_pathOutline(data, outline)) return _arrayObject();
    return _pointArray(outline.in);
}


static jerry_value_t _pathOutTangents(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    PathOutline outline;
    if (!_pathOutline(data, outline)) return _arrayObject();
    return _pointArray(outline.out);
}


static jerry_value_t _pathIsClosed(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    PathOutline outline;
    if (!_pathOutline(data, outline)) return jerry_boolean(false);
    return jerry_boolean(outline.closed);
}


static jerry_value_t _pathPointOnPath(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    if (!data || !data->property || data->property->type != LottieProperty::Type::PathSet) return jerry_undefined();
    auto pathset = static_cast<LottiePathSet*>(data->property);
    auto progress = argsCnt ? _number(args[0]) : 0.0f;
    auto& out = RenderPath::scratch();
    (*pathset)(data->frameNo, out, nullptr, nullptr);
    if (out.empty()) return _point2d({0.0f, 0.0f});
    return _point2d(out.point(progress));
}


static jerry_value_t _pathTangentOnPath(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    if (!data || !data->property || data->property->type != LottieProperty::Type::PathSet) return jerry_undefined();
    auto pathset = static_cast<LottiePathSet*>(data->property);
    auto progress = argsCnt ? _number(args[0]) : 0.0f;
    auto& out = RenderPath::scratch();
    (*pathset)(data->frameNo, out, nullptr, nullptr);
    if (out.empty()) return _point2d({0.0f, 0.0f});
    auto a = out.point(std::max(0.0f, progress - 0.001f));
    auto b = out.point(std::min(1.0f, progress + 0.001f));
    Point t = {b.x - a.x, b.y - a.y};
    auto len = tvg::length(t);
    if (len > 0.0f) {
        t.x /= len;
        t.y /= len;
    }
    return _point2d(t);
}


static void _attachPathMethods(jerry_value_t obj, float frameNo, LottieExpression* exp, LottieProperty* property)
{
    if (!exp || !property) return;
    auto data = [&]() { return _expcontent(exp, frameNo, ExpKind::Property, property); };
    _setMethod(obj, "points", _pathPoints, data());
    _setMethod(obj, "inTangents", _pathInTangents, data());
    _setMethod(obj, "outTangents", _pathOutTangents, data());
    _setMethod(obj, "isClosed", _pathIsClosed, data());
    _setMethod(obj, "createPath", _createPath, data());
    _setMethod(obj, "pointOnPath", _pathPointOnPath, data());
    _setMethod(obj, "tangentOnPath", _pathTangentOnPath, data());
}


static jerry_value_t _createPath(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto rt = _currentRuntime;
    if (!rt || argsCnt < 1 || !jerry_value_is_object(args[0])) return jerry_undefined();

    tvg::Array<Point> pts, in, out;
    _readPointList(args[0], pts);
    _readTangentList(argsCnt > 1 ? args[1] : jerry_undefined(), pts.count, in);
    _readTangentList(argsCnt > 2 ? args[2] : jerry_undefined(), pts.count, out);
    auto closed = argsCnt > 3 && _truthy(args[3]);

    RenderPath shape;
    if (!pts.empty()) {
        shape.moveTo(pts[0]);
        for (uint32_t i = 1; i < pts.count; ++i) {
            shape.cubicTo(pts[i - 1] + out[i - 1], pts[i] + in[i], pts[i]);
        }
        if (closed) {
            shape.cubicTo(pts[pts.count - 1] + out[pts.count - 1], pts[0] + in[0], pts[0]);
            shape.close();
        }
    }

    auto pathset = new LottiePathSet;
    if (shape.pts.count) {
        pathset->value.pts = tvg::malloc<Point>(sizeof(Point) * shape.pts.count);
        memcpy(pathset->value.pts, shape.pts.data, sizeof(Point) * shape.pts.count);
    }
    pathset->value.ptsCnt = (uint16_t)shape.pts.count;
    if (shape.cmds.count) {
        pathset->value.cmds = tvg::malloc<PathCommand>(sizeof(PathCommand) * shape.cmds.count);
        memcpy(pathset->value.cmds, shape.cmds.data, sizeof(PathCommand) * shape.cmds.count);
    }
    pathset->value.cmdsCnt = (uint16_t)shape.cmds.count;
    rt->paths.push(pathset);

    auto obj = jerry_object();
    jerry_object_set_native_ptr(obj, &LottieExpressions::pathTag, pathset);
    auto call = rt->current();
    if (call && call->exp) _attachPathMethods(obj, call->frameNo, call->exp, pathset);
    return obj;
}


static jerry_value_t _pathObject(float frameNo, LottieProperty* property, LottieExpression* exp)
{
    auto obj = _baseValue(frameNo, property);
    _attachPathMethods(obj, frameNo, exp, property);
    return obj;
}


static jerry_value_t _toComp(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    auto layer = data->layer;
    if (!layer || !argsCnt) return jerry_undefined();
    auto& rt = *_currentRuntime;
    Matrix matrix;
    // Implemented later by _layerMatrix; forward declaration below.
    extern bool _tvgLottieLayerMatrix(LottieEvalRuntime* rt, LottieLayer* layer, float frameNo, Matrix& matrix);
    if (!_tvgLottieLayerMatrix(&rt, layer, data->frameNo, matrix)) return jerry_undefined();
    auto point = _point2d(args[0]);
    auto result = _point2d(point * matrix);
    return result;
}


static jerry_value_t _fromComp(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    auto layer = data->layer;
    if (!layer || !argsCnt) return jerry_undefined();
    auto& rt = *_currentRuntime;
    Matrix matrix, inv;
    extern bool _tvgLottieLayerMatrix(LottieEvalRuntime* rt, LottieLayer* layer, float frameNo, Matrix& matrix);
    if (!_tvgLottieLayerMatrix(&rt, layer, data->frameNo, matrix)) return jerry_undefined();
    if (!tvg::inverse(&matrix, &inv)) {
        auto call = rt.current();
        if (call && call->fatalReason == EvalReason::None) call->fatalReason = EvalReason::InvalidMatrix;
        TVGERR("LOTTIE", "Irreversible layer transform at layer %d", layer->ix);
        return jerry_undefined();
    }
    return _point2d(_point2d(args[0]) * inv);
}


static jerry_value_t _layerLookup(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    if (!argsCnt) return jerry_undefined();
    auto layer = jerry_value_is_number(args[0]) ?
                 _layerByIndex(data->root, (int)jerry_value_as_int32(args[0])) :
                 ([&]() { auto name = _name(args[0]); auto ret = _layerByName(data->root, name); tvg::free(name); return ret; })();
    if (!layer) {
        if (auto call = _currentRuntime ? _currentRuntime->current() : nullptr) {
            if (call->reason == EvalReason::None) call->reason = EvalReason::MissingMember;
        }
        return jerry_undefined();
    }
    return _buildLayerObject(_currentRuntime, data->frameNo, layer, data->root, data->exp);
}


static LottieEffect* _effectFind(LottieLayer* layer, const jerry_value_t& arg)
{
    if (!layer) return nullptr;
    if (jerry_value_is_number(arg)) {
        auto idx = (int16_t)jerry_value_as_int32(arg);
        for (auto& p : layer->effects) if (p->ix == idx) return p;
        return nullptr;
    }
    auto name = _name(arg);
    LottieEffect* ret = nullptr;
    for (auto& p : layer->effects) {
        if (_matchName(p->name, name) || _matchName(p->matchName, name)) {
            ret = p;
            break;
        }
    }
    tvg::free(name);
    return ret;
}


static LottieFxCustom::Property* _effectPropFind(LottieEffect* effect, const jerry_value_t& arg)
{
    if (!effect || effect->type != LottieEffect::Custom) return nullptr;
    auto custom = static_cast<LottieFxCustom*>(effect);
    if (jerry_value_is_number(arg)) {
        auto index = jerry_value_as_uint32(arg);
        for (auto& p : custom->props) if (p.index == index) return &p;
        return nullptr;
    }
    auto name = _name(arg);
    LottieFxCustom::Property* ret = nullptr;
    for (auto& p : custom->props) {
        if (_matchName(p.name, name) || _matchName(p.matchName, name)) {
            ret = &p;
            break;
        }
    }
    tvg::free(name);
    return ret;
}


static bool _isLayerControl(const LottieFxCustom::Property* prop)
{
    if (!prop) return false;
    if (prop->rawType == 10) return true;
    static const char suffix[] = "ADBE Layer Control-0001";
    if (!prop->matchName) return false;
    auto len = strlen(prop->matchName);
    auto suffixLen = sizeof(suffix) - 1;
    return len >= suffixLen && !strcmp(prop->matchName + len - suffixLen, suffix);
}


static jerry_value_t _effectProperty(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    if (!argsCnt || !data || data->kind != ExpKind::Effect) return jerry_undefined();
    auto entry = _effectPropFind(data->effect, args[0]);
    auto property = entry ? entry->property : nullptr;
    if (!entry || !property) {
        if (_currentRuntime) {
            if (auto call = _currentRuntime->current()) {
                if (call->reason == EvalReason::None) call->reason = EvalReason::MissingMember;
            }
        }
        return jerry_undefined();
    }

    if (_isLayerControl(entry)) {
        auto rt = _currentRuntime;
        auto exp = data->exp;
        if (!rt || !exp || !exp->layer) return jerry_undefined();
        auto value = _propertyValue(rt, data->frameNo, property, exp, BasePolicy::None);
        auto index = (int)_number(value);
        jerry_value_free(value);
        auto layer = _layerByIndex(exp->layer->precomp, index);
        if (!layer) {
            if (auto call = rt->current()) {
                if (call->reason == EvalReason::None) call->reason = EvalReason::MissingMember;
            }
            return jerry_undefined();
        }
        auto root = layer->precomp ? layer->precomp : exp->layer->precomp;
        return _buildLayerObject(rt, data->frameNo, layer, root, exp);
    }
    return _propertyValue(_currentRuntime, data->frameNo, property, data->exp, BasePolicy::None);
}


static jerry_value_t _access(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    if (!data) return jerry_undefined();
    auto rt = _currentRuntime;
    if (!rt) return jerry_undefined();
    auto call = rt->current();
    auto missing = [&]() {
        if (call && call->reason == EvalReason::None) call->reason = EvalReason::MissingMember;
        return jerry_undefined();
    };

    if (data->kind == ExpKind::CompLayer) {
        return _layerLookup(info, args, argsCnt);
    }

    if (!argsCnt) {
        if (data->kind == ExpKind::Layer || data->kind == ExpKind::Group) return _buildObject(rt, data->frameNo, data->obj, data->exp);
        return jerry_undefined();
    }

    if (data->kind == ExpKind::Layer) {
        auto layer = data->layer;
        if (jerry_value_is_number(args[0])) {
            auto index = jerry_value_as_int32(args[0]);
            if (index == 2) return _buildContentsObject(rt, data->frameNo, layer, data->exp);
            if (index == 3 && layer->transform) return _buildTransformObject(rt, data->frameNo, layer->transform, data->exp);
            if (index == 4) return _buildEffectsObject(rt, data->frameNo, layer, data->exp);
            return missing();
        }
        auto name = _name(args[0]);
        if (_matchName(name, "ADBE Transform Group") || _matchName(name, "Transform")) {
            tvg::free(name);
            return layer->transform ? _buildTransformObject(rt, data->frameNo, layer->transform, data->exp) : jerry_undefined();
        }
        if (_matchName(name, "ADBE Root Vectors Group") || _matchName(name, "ADBE Vectors Group") || _matchName(name, "Contents")) {
            tvg::free(name);
            return _buildContentsObject(rt, data->frameNo, layer, data->exp);
        }
        if (_matchName(name, "ADBE Effect Parade") || _matchName(name, "Effects")) {
            tvg::free(name);
            return _buildEffectsObject(rt, data->frameNo, layer, data->exp);
        }
        auto obj = _contentByName(layer, name, true);
        tvg::free(name);
        if (!obj) return missing();
        return _buildObject(rt, data->frameNo, obj, data->exp);
    }

    if (data->kind == ExpKind::Group) {
        auto group = data->group;
        if (jerry_value_is_number(args[0])) {
            auto index = jerry_value_as_int32(args[0]);
            if (index == 2) return _buildContentsObject(rt, data->frameNo, group, data->exp);
            if (index == 3) {
                auto transform = _groupTransform(group);
                return transform ? _buildTransformObject(rt, data->frameNo, transform, data->exp) : jerry_undefined();
            }
            return missing();
        }
        auto name = _name(args[0]);
        if (_objectNameMatches(group, name)) {
            tvg::free(name);
            return _buildGroupObject(rt, data->frameNo, group, data->exp);
        }
        auto transform = _matchNameObject(group, name);
        if (transform) {
            tvg::free(name);
            return _buildTransformObject(rt, data->frameNo, static_cast<LottieTransform*>(transform), data->exp);
        }
        if (_matchName(name, "ADBE Vectors Group") || _matchName(name, "Contents") || _matchName(name, "ADBE Root Vectors Group")) {
            tvg::free(name);
            return _buildContentsObject(rt, data->frameNo, group, data->exp);
        }
        auto obj = _contentByName(group, name, true);
        tvg::free(name);
        if (!obj) return missing();
        return _buildObject(rt, data->frameNo, obj, data->exp);
    }

    if (data->kind == ExpKind::Contents) {
        auto group = data->group;
        if (jerry_value_is_number(args[0])) {
            auto obj = _contentByOrder(group, jerry_value_as_int32(args[0]));
            if (!obj) return missing();
            return _buildObject(rt, data->frameNo, obj, data->exp);
        }
        auto name = _name(args[0]);
        auto obj = _contentByName(group, name, false);
        if (!obj) obj = _contentByName(group, name, true);
        tvg::free(name);
        if (!obj) return missing();
        return _buildObject(rt, data->frameNo, obj, data->exp);
    }

    if (data->kind == ExpKind::Transform || data->kind == ExpKind::Shape) {
        auto owner = data->obj;
        LottieProperty* prop = nullptr;
        if (jerry_value_is_number(args[0])) {
            prop = owner->property((uint16_t)jerry_value_as_int32(args[0]));
        } else {
            auto name = _name(args[0]);
            prop = _propertyByName(owner, name);
            tvg::free(name);
        }
        if (!prop) return missing();
        return _propertyValue(rt, data->frameNo, prop, data->exp, BasePolicy::None);
    }

    if (data->kind == ExpKind::Effects) {
        auto effect = _effectFind(data->layer, args[0]);
        if (!effect) return missing();
        return _buildEffectObject(rt, data->frameNo, effect, data->exp);
    }

    if (data->kind == ExpKind::Effect) {
        return _effectProperty(info, args, argsCnt);
    }

    return jerry_undefined();
}


static jerry_value_t _addsub(const jerry_value_t args[], float addsub)
{
    //string + string
    if (jerry_value_is_string(args[0]) || jerry_value_is_string(args[1])) {
        auto a = _name(args[0]);
        auto b = _name(args[1]);
        auto ret = tvg::concat(a, b);
        auto val = jerry_string_sz(ret);
        tvg::free(ret);
        tvg::free(a);
        tvg::free(b);
        return val;
    }

    Point v1{}, v2{};
    auto n1 = _number(args[0], v1);
    auto n2 = _number(args[1], v2);

    //1d + 1d
    if (n1 && n2) return jerry_number(v1.x + (addsub * v2.x));

    //2d + 2d
    if (!n1 && !n2) return _point2d(v1 + (addsub * v2));

    // 2d + 1d?
    if (n1) {
        v2.x = v1.x + (addsub * v2.x);
        return _point2d(v2);
    } else {
        v1.x = v1.x + (addsub * v2.x);
        return _point2d(v1);
    }
}


static jerry_value_t _muldiv(const jerry_value_t arg1, float arg2)
{
    float v[3] = {};
    int dim = 0;
    if (!_readVector(arg1, v, dim)) return jerry_number(NAN);
    if (dim == 1) return jerry_number(v[0] * arg2);

    auto obj = jerry_object();
    for (int i = 0; i < dim; ++i) {
        auto n = jerry_number(v[i] * arg2);
        jerry_object_set_index(obj, i, n);
        jerry_value_free(n);
    }
    return obj;
}


static jerry_value_t _add(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    if (argsCnt < 2) return jerry_undefined();
    return _addsub(args, 1.0f);
}


static jerry_value_t _sub(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    if (argsCnt < 2) return jerry_undefined();
    return _addsub(args, -1.0f);
}


static jerry_value_t _mul(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    if (argsCnt < 2) return jerry_undefined();
    return _muldiv(args[0], _number(args[1]));
}


static jerry_value_t _div(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    if (argsCnt < 2) return jerry_undefined();
    return _muldiv(args[0], 1.0f / _number(args[1]));
}


static jerry_value_t _mod(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    if (argsCnt < 2) return jerry_undefined();
    return jerry_number(fmod(_number(args[0]), _number(args[1])));
}


static jerry_value_t _interp(float t, const jerry_value_t args[], int argsCnt)
{
    auto tMin = 0.0f;
    auto tMax = 1.0f;
    int idx = 0;

    if (argsCnt > 4) {
        tMin = _number(args[1]);
        tMax = _number(args[2]);
        idx += 2;
    }

    t = (t - tMin) / (tMax - tMin);
    if (t < 0) t = 0.0f;
    else if (t > 1) t = 1.0f;

    //2d
    if (jerry_value_is_object(args[idx + 1]) && jerry_value_is_object(args[idx + 2])) {
        return _point2d(tvg::lerp(_point2d(args[idx + 1]), _point2d(args[idx + 2]), t));
    }

    //1d
    return jerry_number(tvg::lerp(_number(args[idx + 1]), _number(args[idx + 2]), t));
}


static jerry_value_t _linear(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    if (argsCnt < 3) return jerry_undefined();
    auto t = _number(args[0]);
    return _interp(t, args, argsCnt);
}


static jerry_value_t _ease(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    if (argsCnt < 3) return jerry_undefined();
    auto t = _number(args[0]);
    t = (t < 0.5f) ? (4 * t * t * t) : (1.0f - powf(-2.0f * t + 2.0f, 3) * 0.5f);
    return _interp(t, args, argsCnt);
}


static jerry_value_t _easeIn(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    if (argsCnt < 3) return jerry_undefined();
    auto t = _number(args[0]);
    t = t * t * t;
    return _interp(t, args, argsCnt);
}


static jerry_value_t _easeOut(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    if (argsCnt < 3) return jerry_undefined();
    auto t = _number(args[0]);
    t = 1.0f - powf(1.0f - t, 3);
    return _interp(t, args, argsCnt);
}


static jerry_value_t _clamp(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto num = _number(args[0]);
    auto limit1 = _number(args[1]);
    auto limit2 = _number(args[2]);

    //clamping
    if (num < limit1) num = limit1;
    if (num > limit2) num = limit2;

    return jerry_number(num);
}


static jerry_value_t _dot(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    if (argsCnt < 2) return jerry_undefined();
    return jerry_number(tvg::dot(_point2d(args[0]), _point2d(args[1])));
}


static jerry_value_t _cross(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    if (argsCnt < 2) return jerry_undefined();
    return jerry_number(tvg::cross(_point2d(args[0]), _point2d(args[1])));
}


static jerry_value_t _normalize(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    if (!argsCnt) return jerry_undefined();
    auto pt = _point2d(args[0]);
    return _point2d(pt / tvg::length(pt));
}


static jerry_value_t _length(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    if (!argsCnt) return jerry_number(NAN);
    float a[3] = {}, b[3] = {};
    int dimA = 0, dimB = 0;
    if (!_readVector(args[0], a, dimA)) return jerry_number(NAN);

    if (argsCnt == 1) {
        double sum = 0.0;
        for (int i = 0; i < dimA; ++i) sum += double(a[i]) * double(a[i]);
        return jerry_number(float(sqrt(sum)));
    }

    if (!_readVector(args[1], b, dimB)) return jerry_number(NAN);
    int dim = std::max(dimA, dimB);
    double sum = 0.0;
    for (int i = 0; i < dim; ++i) {
        double diff = double(a[i]) - double(b[i]);
        sum += diff * diff;
    }
    return jerry_number(float(sqrt(sum)));
}


static jerry_value_t _random(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    return jerry_number(_rand());
}


static jerry_value_t _deg2rad(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    return jerry_number(deg2rad(_number(args[0])));
}


static jerry_value_t _rad2deg(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    return jerry_number(rad2deg(_number(args[0])));
}


static jerry_value_t _valueAtTime(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    auto exp = data->exp;
    auto time = argsCnt ? _number(args[0]) : 0.0f;
    auto frameNo = exp->comp->frameAtTime(time);
    return _baseValue(frameNo, exp->property);
}


static jerry_value_t _nearestKey(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto exp = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb))->exp;
    auto time = argsCnt ? _number(args[0]) : 0.0f;
    auto frameNo = exp->comp->frameAtTime(time);
    //AE key indices are 1-based.
    auto index = jerry_number((float)(exp->property->nearest(frameNo) + 1));
    auto obj = jerry_object();
    jerry_object_set_sz(obj, EXP_INDEX, index);
    jerry_object_set_sz(obj, EXP_VALUE, index);
    jerry_value_free(index);
    return obj;
}


static jerry_value_t _velocity(Point& prv, Point& cur, float elapsed)
{
    return _point2d({(cur.x - prv.x) / elapsed, (cur.y - prv.y) / elapsed});
}


static jerry_value_t _velocityAtTime(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto exp = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb))->exp;
    auto key = exp->property->nearest(exp->comp->frameAtTime(argsCnt ? _number(args[0]) : 0.0f));
    auto pframe = exp->property->frameNo(key - 1);
    auto cframe = exp->property->frameNo(key);
    auto elapsed = (cframe - pframe) / (exp->comp->frameRate);
    //At/before the first key both samples land on the same key: the property is constant there.
    auto stationary = !(elapsed > 0.0f) || !std::isfinite(elapsed);

    //compute the velocity
    switch (exp->property->type) {
        case LottieProperty::Type::Float: {
            if (stationary) return jerry_number(0.0f);
            auto prv = (*static_cast<LottieFloat*>(exp->property))(pframe);
            auto cur = (*static_cast<LottieFloat*>(exp->property))(cframe);
            return jerry_number((cur - prv) / elapsed);
        }
        case LottieProperty::Type::Scalar: {
            if (stationary) return _point2d({0.0f, 0.0f});
            auto prv = (*static_cast<LottieScalar*>(exp->property))(pframe);
            auto cur = (*static_cast<LottieScalar*>(exp->property))(cframe);
            return _velocity(prv, cur, elapsed);
        }
        case LottieProperty::Type::Vector: {
            if (stationary) return _point2d({0.0f, 0.0f});
            auto prv = (*static_cast<LottieVector*>(exp->property))(pframe);
            auto cur = (*static_cast<LottieVector*>(exp->property))(cframe);
            return _velocity(prv, cur, elapsed);
        }
        default: TVGLOG("LOTTIE", "Non supported type for velocityAtTime?");
    }
    return jerry_undefined();
}


static jerry_value_t _speedAtTime(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto exp = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb))->exp;
    auto key = exp->property->nearest(exp->comp->frameAtTime(argsCnt ? _number(args[0]) : 0.0f));
    auto pframe = exp->property->frameNo(key - 1);
    auto cframe = exp->property->frameNo(key);

    Point cur, prv;

    //compute the velocity
    switch (exp->property->type) {
        case LottieProperty::Type::Scalar: {
            prv = (*static_cast<LottieScalar*>(exp->property))(pframe);
            cur = (*static_cast<LottieScalar*>(exp->property))(cframe);
            break;
        }
        case LottieProperty::Type::Vector: {
            prv = (*static_cast<LottieVector*>(exp->property))(pframe);
            cur = (*static_cast<LottieVector*>(exp->property))(cframe);
            break;
        }
        default: {
            TVGLOG("LOTTIE", "Non supported type for speedAtTime?");
            return jerry_undefined();
        }
    }

    auto elapsed = (cframe - pframe) / (exp->comp->frameRate);
    if (!(elapsed > 0.0f) || !std::isfinite(elapsed)) return jerry_number(0.0f);
    auto speed = sqrtf(pow(cur.x - prv.x, 2) + pow(cur.y - prv.y, 2)) / elapsed;
    return jerry_number(speed);
}


static jerry_value_t _wiggle(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    if (argsCnt < 2 || !data || !data->exp || !data->exp->property) return jerry_undefined();
    auto freq = _number(args[0]);
    auto amp = _number(args[1]);
    auto octaves = (argsCnt > 2) ? jerry_value_as_int32(args[2]) : 1;
    if (octaves < 0 || octaves > 32) return jerry_undefined();
    auto ampm = (argsCnt > 3) ? _number(args[3]) : 0.5f;
    auto time = (argsCnt > 4) ? _number(args[4]) : data->exp->comp->timeAtFrame(data->frameNo);

    auto property = data->exp->property;
    auto type = property->type;
    auto scalar = type == LottieProperty::Type::Float || type == LottieProperty::Type::Integer || type == LottieProperty::Type::Opacity;
    float scalarResult = 0.0f;
    Point result = {0.0f, 0.0f};
    Point3 result3 = {0.0f, 0.0f, 0.0f};

    switch (type) {
        case LottieProperty::Type::Vector: result = (*static_cast<LottieVector*>(property))(data->frameNo); break;
        case LottieProperty::Type::Scalar: result = (*static_cast<LottieScalar*>(property))(data->frameNo); break;
        case LottieProperty::Type::Float: scalarResult = (*static_cast<LottieFloat*>(property))(data->frameNo); break;
        case LottieProperty::Type::Integer: scalarResult = (float)(*static_cast<LottieInteger*>(property))(data->frameNo); break;
        case LottieProperty::Type::Opacity: scalarResult = (*static_cast<LottieOpacity*>(property))(data->frameNo) / 2.55f; break;
        case LottieProperty::Type::Scalar3: result3 = (*static_cast<LottieScalar3*>(property))(data->frameNo); break;
        default: break;
    }

    //A zero amplitude must preserve the base value exactly (even where perlin noise is non-finite).
    if (amp == 0.0f) {
        if (scalar) return jerry_number(scalarResult);
        if (type == LottieProperty::Type::Scalar3) return _point3d(result3);
        return _point2d(result);
    }

    auto perlin1D = [](float x, int seed) {
        if (!std::isfinite(x) || fabsf(x) > 1.0e9f) return NAN;
        auto x0 = (int)floorf(x);
        auto x1 = x0 + 1;
        auto fx = x - (float)x0;

        // Apply quintic fade curve for smooth interpolation
        // Quintic fade curve for smooth interpolation (6t^5 - 15t^4 + 10t^3)
        // Used in Perlin noise for smoother transitions than linear interpolation
        auto u = fx * fx * fx * (fx * (fx * 6.0f - 15.0f) + 10.0f);

        // Simplified gradient function for 1D Perlin noise
        // Deterministic random generator using glibc's LCG algorithm
        auto gradient1D = [](int64_t seed) -> float {
            seed = (seed * 1103515245 + 12345) & 0x7fffffff;
            return float(static_cast<double>(seed) / 2147483647) < 0.5f ? -1.0f : 1.0f;
        };

        // Calculate dot products (in 1D, this is just multiplication with distance)
        auto d0 = gradient1D(x0 * 100000LL + seed) * fx;
        auto d1 = gradient1D(x1 * 100000LL + seed) * (fx - 1.0f);

        // Interpolate between the two gradient influences and scale the result by 3.0
        return tvg::lerp(d0, d1, u) * 3.0f;
    };

    for (int o = 0; o < octaves; ++o) {
        auto repeat = time * freq;
        if (scalar) {
            //Scalar properties (Float/Integer/Opacity) only wiggle along the single value channel.
            scalarResult += perlin1D(repeat, (1000000 + o)) * amp;
        } else if (type == LottieProperty::Type::Scalar3) {
            //Factors (1000000, 2000000, 3000000) separate the channels and prevent seed collisions across octaves.
            result3.x += perlin1D(repeat, (1000000 + o)) * amp;
            result3.y += perlin1D(repeat, (2000000 + o)) * amp;
            result3.z += perlin1D(repeat, (3000000 + o)) * amp;
        } else {
            //Factors (1000000, 2000000) to separate X/Y axes to prevent seed collisions across octaves.
            result.x += perlin1D(repeat, (1000000 + o)) * amp;
            result.y += perlin1D(repeat, (2000000 + o)) * amp;
        }
        freq *= 2.0f;
        amp *= ampm;
    }

    if (scalar) return jerry_number(scalarResult);
    if (type == LottieProperty::Type::Scalar3) return _point3d(result3);
    return _point2d(result);
}


static jerry_value_t _temporalWiggle(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    if (argsCnt < 2) return jerry_undefined();
    auto freq = _number(args[0]);
    auto amp = _number(args[1]);
    auto octaves = (argsCnt > 2) ? jerry_value_as_int32(args[2]) : 1;
    if (octaves < 0 || octaves > 32) return jerry_undefined();
    auto ampm = (argsCnt > 3) ? _number(args[3]) : 5.0f;
    auto time = (argsCnt > 4) ? _number(args[4]) : data->exp->comp->timeAtFrame(data->frameNo);
    auto wiggleTime = time;

    for (int o = 0; o < octaves; ++o) {
        if (!std::isfinite(time * freq) || fabsf(time * freq) > 65536.0f) return jerry_undefined();
        auto repeat = int(time * freq);
        auto frac = (time * freq - float(repeat));
        for (int i = 0; i < repeat; ++i) {
            wiggleTime += (_rand() * 2.0f - 1.0f) * amp * frac;
        }
        freq *= 2.0f;
        amp *= ampm;
    }

    return _baseValue(data->exp->comp->frameAtTime(wiggleTime), data->exp->property);
}


static LottieProperty::Loop _loopCommon(const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto mode = LottieProperty::Loop::InCycle;

    if (argsCnt > 0) {
        auto name = _name(args[0]);
        if (!strcmp(name, EXP_CYCLE)) mode = LottieProperty::Loop::InCycle;
        else if (!strcmp(name, EXP_PINGPONG)) mode = LottieProperty::Loop::InPingPong;
        else if (!strcmp(name, EXP_OFFSET)) mode = LottieProperty::Loop::InOffset;
        else if (!strcmp(name, EXP_CONTINUE)) mode = LottieProperty::Loop::InContinue;
        tvg::free(name);
    }

    if (mode != LottieProperty::Loop::InCycle && mode != LottieProperty::Loop::InPingPong) {
        TVGLOG("LOTTIE", "Not supported loopIn type = %d", (int) mode);
    }
    return mode;
}


#define LOOP_OUT_OFFSET 4

static jerry_value_t _loopOut(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    auto mode = static_cast<LottieProperty::Loop>((int) _loopCommon(args, argsCnt) + LOOP_OUT_OFFSET);
    if (mode == LottieProperty::Loop::InOffset || mode == LottieProperty::Loop::OutOffset ||
        mode == LottieProperty::Loop::InContinue || mode == LottieProperty::Loop::OutContinue) return jerry_undefined();
    auto key = (argsCnt > 1) ? jerry_value_as_int32(args[1]) : 0;
    return _baseValue(data->exp->property->loop(data->frameNo, key, mode, FLT_MAX), data->exp->property);
}


static jerry_value_t _loopOutDuration(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    auto mode = static_cast<LottieProperty::Loop>((int) _loopCommon(args, argsCnt) + LOOP_OUT_OFFSET);
    auto out = (argsCnt > 1) ? data->exp->comp->frameAtTime(_number(args[1])) : FLT_MAX;
    return _baseValue(data->exp->property->loop(data->frameNo, 0, mode, out), data->exp->property);
}


static jerry_value_t _loopIn(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    auto mode = _loopCommon(args, argsCnt);
    if (mode == LottieProperty::Loop::InOffset || mode == LottieProperty::Loop::OutOffset ||
        mode == LottieProperty::Loop::InContinue || mode == LottieProperty::Loop::OutContinue) return jerry_undefined();
    auto key = (argsCnt > 1) ? jerry_value_as_int32(args[1]) : 0;
    return _baseValue(data->exp->property->loop(data->frameNo, key, mode, FLT_MAX), data->exp->property);
}


static jerry_value_t _loopInDuration(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    auto mode = _loopCommon(args, argsCnt);
    auto in = (argsCnt > 1) ? data->exp->comp->frameAtTime(_number(args[1])) : FLT_MAX;
    return _baseValue(data->exp->property->loop(data->frameNo, 0, mode, in), data->exp->property);
}


static jerry_value_t _keyOutOfRange()
{
    static const char code[] = "throw new Error('key index out of range');";
    return jerry_eval((const jerry_char_t*)code, sizeof(code) - 1, JERRY_PARSE_NO_OPTS);
}


static jerry_value_t _key(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto exp = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb))->exp;
    if (!exp || !exp->property) return jerry_undefined();
    auto key = argsCnt ? (jerry_value_is_number(args[0]) ? jerry_value_as_int32(args[0]) : (int32_t)_number(args[0])) : 0;
    //AE key indices are 1-based and out-of-range access is a catchable JS exception.
    if (key < 1 || (uint32_t)key > exp->property->frameCnt()) return _keyOutOfRange();
    auto frameNo = exp->property->frameNo(key - 1);
    auto time = jerry_number(exp->comp->timeAtFrame(frameNo));
    auto value = _baseValue(frameNo, exp->property);

    auto obj = jerry_object();
    jerry_object_set_sz(obj, EXP_TIME, time);
    auto index = jerry_number((float)key);
    jerry_object_set_sz(obj, EXP_INDEX, index);
    jerry_object_set_sz(obj, EXP_VALUE, value);

    //direct access, key[0], key[1]
    if (exp->property->type == LottieProperty::Type::Float || exp->property->type == LottieProperty::Type::Integer) {
        jerry_object_set_index(obj, 0, value);
    } else if (exp->property->type == LottieProperty::Type::Scalar || exp->property->type == LottieProperty::Type::Vector) {
        auto v0 = jerry_object_get_index(value, 0);
        auto v1 = jerry_object_get_index(value, 1);
        jerry_object_set_index(obj, 0, v0);
        jerry_object_set_index(obj, 1, v1);
        jerry_value_free(v0);
        jerry_value_free(v1);
    }

    jerry_value_free(time);
    jerry_value_free(index);
    jerry_value_free(value);
    return obj;
}


static jerry_value_t _propertyGroup(const jerry_call_info_t* info, const jerry_value_t args[], const jerry_length_t argsCnt)
{
    auto data = static_cast<ExpContent*>(jerry_object_get_native_ptr(info->function, &freeCb));
    auto exp = data->exp;
    if (!exp || !exp->property || argsCnt < 1) return jerry_undefined();
    auto level = jerry_value_as_int32(args[0]);
    if (level <= 0) return jerry_undefined();

    LottieObject* current = exp->property->owner;
    for (int i = 1; i <= level; ++i) {
        if (!current) return jerry_undefined();
        if (i == level) break;
        if (current->type == LottieObject::Transform) {
            auto transform = static_cast<LottieTransform*>(current);
            current = transform->container;
        } else {
            current = current->container;
        }
    }
    if (!current) return jerry_undefined();

    if (current->type == LottieObject::Transform) {
        return _buildTransformObject(_currentRuntime, data->frameNo, static_cast<LottieTransform*>(current), exp);
    }
    if (current->type == LottieObject::Group) {
        return _buildGroupObject(_currentRuntime, data->frameNo, static_cast<LottieGroup*>(current), exp);
    }
    if (current->type == LottieObject::Layer) {
        return _buildLayerObject(_currentRuntime, data->frameNo, static_cast<LottieLayer*>(current), static_cast<LottieLayer*>(current)->precomp, exp);
    }
    return _buildShapeObject(_currentRuntime, data->frameNo, current, exp);
}


static void _buildPropertyBindings(LottieEvalRuntime* rt, jerry_value_t target, float frameNo, LottieExpression* exp)
{
    if (!exp || !exp->property) return;
    auto base = (exp->property->type == LottieProperty::Type::PathSet) ?
                _pathObject(frameNo, exp->property, exp) : _baseValue(frameNo, exp->property);
    jerry_object_set_sz(target, EXP_VALUE, base);
    jerry_value_free(base);

    auto addExpMethod = [&](const char* key, jerry_external_handler_t handler) {
        _setMethod(target, key, handler, _expcontent(exp, frameNo, ExpKind::Property, exp->property));
    };

    addExpMethod("valueAtTime", _valueAtTime);
    addExpMethod("velocityAtTime", _velocityAtTime);
    addExpMethod("speedAtTime", _speedAtTime);
    addExpMethod("key", _key);
    addExpMethod("nearestKey", _nearestKey);
    addExpMethod("wiggle", _wiggle);
    addExpMethod("temporalWiggle", _temporalWiggle);
    addExpMethod("propertyGroup", _propertyGroup);
    addExpMethod("loopIn", _loopIn);
    addExpMethod("loopOut", _loopOut);
    addExpMethod("loopInDuration", _loopInDuration);
    addExpMethod("loopOutDuration", _loopOutDuration);
    addExpMethod("createPath", _createPath);

    _setNumber(target, "velocity", 0.0f);
    _setNumber(target, "speed", 0.0f);
    _setNumber(target, "propertyIndex", (float)exp->property->ix);
    _setNumber(target, "numKeys", (float)exp->property->frameCnt());

    auto content = _method(_access, _expcontent(exp, frameNo, ExpKind::Layer, exp->layer));
    jerry_object_set_sz(target, EXP_CONTENT, content);
    jerry_value_free(content);

    auto effects = _method(_access, _expcontent(exp, frameNo, ExpKind::Effects, exp->layer));
    jerry_object_set_sz(target, EXP_EFFECT, effects);
    jerry_value_free(effects);

    if (exp->property->type == LottieProperty::Type::PathSet) {
        addExpMethod("points", _pathPoints);
        addExpMethod("inTangents", _pathInTangents);
        addExpMethod("outTangents", _pathOutTangents);
        addExpMethod("isClosed", _pathIsClosed);
        addExpMethod("pointOnPath", _pathPointOnPath);
        addExpMethod("tangentOnPath", _pathTangentOnPath);
    }
}


static void _buildCompObject(LottieEvalRuntime* rt, jerry_value_t target, float frameNo, LottieRootLayer* root, LottieExpression* exp)
{
    auto comp = exp->comp;
    _setNumber(target, EXP_WIDTH, comp->w);
    _setNumber(target, EXP_HEIGHT, comp->h);
    _setNumber(target, "duration", comp->duration());
    _setNumber(target, "frameDuration", 1.0f / comp->frameRate);
    if (comp->name) _setString(target, EXP_NAME, comp->name);
    _setNumber(target, "numLayers", (float)root->children.count);

    auto layer = _method(_access, _expcontent(exp, frameNo, ExpKind::CompLayer, root, root));
    jerry_object_set_sz(target, "layer", layer);
    jerry_value_free(layer);
}


static void _snapshotGlobals(LottieEvalRuntime* rt, CallState* call)
{
    for (uint32_t i = 0; i < GLOBAL_KEY_COUNT; ++i) {
        call->savedGlobals[i] = jerry_object_get_sz(rt->global, _globalKeys[i]);
    }
    call->savedRandom = randomState;
}


static void _restoreGlobals(LottieEvalRuntime* rt, CallState* call)
{
    for (uint32_t i = 0; i < GLOBAL_KEY_COUNT; ++i) {
        jerry_object_set_sz(rt->global, _globalKeys[i], call->savedGlobals[i]);
        jerry_value_free(call->savedGlobals[i]);
        call->savedGlobals[i] = jerry_undefined();
    }
    randomState = call->savedRandom;
}


static jerry_value_t _evaluateRange(LottieEvalRuntime* rt, float frameNo, LottieExpression* exp)
{
    auto global = rt->global;
    auto comp = exp->comp;

    auto time = jerry_number(exp->layer->precomp == comp->root ? comp->timeAtFrame(frameNo) : frameNo / comp->frameRate);
    jerry_object_set_sz(global, EXP_TIME, time);
    jerry_value_free(time);

    _setNumber(global, EXP_INDEX, (float)exp->layer->ix);
    _setNumber(global, "inPoint", exp->layer->inPoint / comp->frameRate);
    _setNumber(global, "outPoint", exp->layer->outPoint / comp->frameRate);
    _setBool(global, "hasParent", exp->layer->parent != nullptr);
    _setBool(global, "active", frameNo >= exp->layer->inPoint && frameNo < exp->layer->outPoint);
    if (exp->layer->parent) {
        auto parent = _buildLayerObject(rt, frameNo, exp->layer->parent, exp->layer->precomp, exp, 1);
        jerry_object_set_sz(global, "parent", parent);
        jerry_value_free(parent);
    } else {
        auto undef = jerry_undefined();
        jerry_object_set_sz(global, "parent", undef);
    }

    auto compFn = _method(_access, _expcontent(exp, frameNo, ExpKind::CompLayer, comp->root, comp->root));
    jerry_object_set_sz(global, "comp", compFn);
    jerry_value_free(compFn);

    auto thisComp = jerry_object();
    _buildCompObject(rt, thisComp, frameNo, exp->layer->precomp, exp);
    jerry_object_set_sz(global, "thisComp", thisComp);
    jerry_value_free(thisComp);

    auto thisLayer = _buildLayerObject(rt, frameNo, exp->layer, exp->layer->precomp, exp);
    jerry_object_set_sz(global, "thisLayer", thisLayer);
    jerry_value_free(thisLayer);

    auto toComp = _method(_toComp, _expcontent(exp, frameNo, ExpKind::Layer, exp->layer));
    jerry_object_set_sz(global, "toComp", toComp);
    jerry_value_free(toComp);

    auto fromComp = _method(_fromComp, _expcontent(exp, frameNo, ExpKind::Layer, exp->layer));
    jerry_object_set_sz(global, "fromComp", fromComp);
    jerry_value_free(fromComp);

    auto fromCompToSurface = _method(_fromComp, _expcontent(exp, frameNo, ExpKind::Layer, exp->layer));
    jerry_object_set_sz(global, "fromCompToSurface", fromCompToSurface);
    jerry_value_free(fromCompToSurface);

    auto thisProperty = _buildThisProperty(rt, frameNo, exp);
    jerry_object_set_sz(global, "thisProperty", thisProperty);
    jerry_value_free(thisProperty);

    _buildPropertyBindings(rt, global, frameNo, exp);

    if (exp->object && exp->object->type == LottieObject::Transform) {
        auto transform = static_cast<LottieTransform*>(exp->object);
        auto tf = _buildTransformObject(rt, frameNo, transform, exp, false);
        jerry_object_set_sz(global, "transform", tf);
        jerry_value_free(tf);
        _populateTransformFields(rt, global, frameNo, transform, exp, BasePolicy::Self, false);
    }

    static const char prefix[] = "(function(){\nvar $bm_rt;\n";
    static const char suffix[] = "\n;return $bm_rt;\n})()";
    auto codeLen = strlen(exp->code);
    auto len = sizeof(prefix) - 1 + codeLen + sizeof(suffix) - 1;
    auto source = tvg::malloc<char>(len + 1);
    memcpy(source, prefix, sizeof(prefix) - 1);
    memcpy(source + sizeof(prefix) - 1, exp->code, codeLen);
    memcpy(source + sizeof(prefix) - 1 + codeLen, suffix, sizeof(suffix) - 1);
    source[len] = '\0';

    auto eval = jerry_eval((jerry_char_t*)source, len, JERRY_PARSE_NO_OPTS);
    tvg::free(source);
    if (jerry_value_is_exception(eval)) {
        if (rt->exhausted) {
            if (auto call = rt->current()) call->fatalReason = EvalReason::BudgetExceeded;
        } else if (comp->cancelled && comp->cancelled->load()) {
            if (auto call = rt->current()) call->fatalReason = EvalReason::Cancelled;
        } else if (auto call = rt->current()) {
            call->exception = true;
        }
        TVGERR("LOTTIE", "Failed to dispatch the expressions!");
        jerry_value_free(eval);
        return jerry_undefined();
    }
    return eval;
}


LottieEvalRuntime::LottieEvalRuntime(LottieExpressions* engine, LottieComposition* comp, float frame) : engine(engine), frameComp(comp), frameNo(frame)
{
    jerry_init(JERRY_INIT_EMPTY);
    jerry_register_magic_strings(_magicStrings, MAGIC_STRING_COUNT, _magicLengths);
    global = jerry_current_realm();
    _buildMath(global);
    cacheHolder = jerry_object();
    jerry_halt_handler([](void* user) -> jerry_value_t {
        auto rt = static_cast<LottieEvalRuntime*>(user);
        auto call = rt->current();
        auto comp = call ? call->exp->comp : rt->frameComp;
        if (comp && comp->cancelled && comp->cancelled->load()) {
            return jerry_boolean(true);
        }
        if (!rt->remaining || !comp || !comp->remaining || jerry_heap_pressure()) {
            rt->exhausted = true;
            return jerry_boolean(true);
        }
        --rt->remaining;
        --comp->remaining;
        return jerry_undefined();
    }, this, 64);
}


LottieEvalRuntime::~LottieEvalRuntime()
{
    for (auto& c : calls) delete c;
    calls.reset();
    active.reset();
    cache.reset();
    jerry_value_free(global);
    jerry_value_free(cacheHolder);
    jerry_cleanup();
    for (auto& p : paths) delete p;
    paths.reset();
}


static bool _isTransformProperty(LottieProperty* prop)
{
    return prop && prop->owner && prop->owner->type == LottieObject::Transform;
}


/************************************************************************/
/* Layer transform evaluation for toComp()/fromComp()                   */
/************************************************************************/

static void _dimension3dValues(LottieEvalRuntime* rt, float frameNo, LottieTransform* transform, LottieExpression* exp, Matrix& m, float angle)
{
    auto rxValue = _propertyValue(rt, frameNo, &transform->ddd->rx, exp, BasePolicy::Any);
    auto ryValue = _propertyValue(rt, frameNo, &transform->ddd->ry, exp, BasePolicy::Any);
    auto rzValue = _propertyValue(rt, frameNo, &transform->rotation, exp, BasePolicy::Any);
    auto rx = _number(rxValue);
    auto ry = _number(ryValue);
    auto rz = _number(rzValue);
    jerry_value_free(rxValue);
    jerry_value_free(ryValue);
    jerry_value_free(rzValue);
    auto x = deg2rad(rx);
    auto y = deg2rad(ry);
    auto z = deg2rad(rz) + angle;

    auto sx = sinf(x), sy = sinf(y), sz = sinf(z);
    auto cx = cosf(x), cy = cosf(y), cz = cosf(z);

    auto ri00 = cy * cz;
    auto ri01 = -cy * sz;
    auto ri10 = sx * sy * cz + cx * sz;
    auto ri11 = -sx * sy * sz + cx * cz;

    auto orientValue = _propertyValue(rt, frameNo, &transform->ddd->orient, exp, BasePolicy::Any);
    auto oxValue = jerry_object_get_index(orientValue, 0);
    auto oyValue = jerry_object_get_index(orientValue, 1);
    auto ozValue = jerry_object_get_index(orientValue, 2);
    Point3 o = {
      jerry_value_is_number(oxValue) ? jerry_value_as_number(oxValue) : 0.0f,
      jerry_value_is_number(oyValue) ? jerry_value_as_number(oyValue) : 0.0f,
      jerry_value_is_number(ozValue) ? jerry_value_as_number(ozValue) : 0.0f
    };
    jerry_value_free(oxValue);
    jerry_value_free(oyValue);
    jerry_value_free(ozValue);
    jerry_value_free(orientValue);

    if (o.x == 0.0f && o.y == 0.0f && o.z == 0.0f) {
        m.e11 = ri00;
        m.e12 = ri01;
        m.e21 = ri10;
        m.e22 = ri11;
        return;
    }

    auto ri02 = sy;
    auto ri12 = -sx * cy;

    auto ox = deg2rad(o.x);
    auto oy = deg2rad(o.y);
    auto oz = deg2rad(o.z);

    auto sox = sinf(ox), soy = sinf(oy), soz = sinf(oz);
    auto cox = cosf(ox), coy = cosf(oy), coz = cosf(oz);

    auto ro00 = coy * coz;
    auto ro01 = -coy * soz;
    auto ro10 = sox * soy * coz + cox * soz;
    auto ro11 = -sox * soy * soz + cox * coz;
    auto ro20 = -cox * soy * coz + sox * soz;
    auto ro21 = cox * soy * soz + sox * coz;

    m.e11 = ri00 * ro00 + ri01 * ro10 + ri02 * ro20;
    m.e12 = ri00 * ro01 + ri01 * ro11 + ri02 * ro21;
    m.e21 = ri10 * ro00 + ri11 * ro10 + ri12 * ro20;
    m.e22 = ri10 * ro01 + ri11 * ro11 + ri12 * ro21;
}


static void _skewMatrix(Matrix* m, float angleDeg, float axisDeg)
{
    auto angle = -deg2rad(angleDeg);
    auto tanVal = tanf(angle);

    axisDeg = fmod(axisDeg, 180.0f);
    if (fabsf(axisDeg) < 0.01f || fabsf(axisDeg - 180.0f) < 0.01f || fabsf(axisDeg + 180.0f) < 0.01f) {
        float cosVal = cosf(deg2rad(axisDeg));
        auto B = cosVal * cosVal * tanVal;
        m->e12 += B * m->e11;
        m->e22 += B * m->e21;
        return;
    } else if (fabsf(axisDeg - 90.0f) < 0.01f || fabsf(axisDeg + 90.0f) < 0.01f) {
        float sinVal = -sinf(deg2rad(axisDeg));
        auto C = sinVal * sinVal * tanVal;
        m->e11 -= C * m->e12;
        m->e21 -= C * m->e22;
        return;
    }

    auto axis = -deg2rad(axisDeg);
    auto cosVal = cosf(axis);
    auto sinVal = sinf(axis);
    auto A = sinVal * cosVal * tanVal;
    auto B = cosVal * cosVal * tanVal;
    auto C = sinVal * sinVal * tanVal;

    auto e11 = m->e11;
    auto e21 = m->e21;
    m->e11 = (1.0f - A) * e11 - C * m->e12;
    m->e12 = B * e11 + (1.0f + A) * m->e12;
    m->e21 = (1.0f - A) * e21 - C * m->e22;
    m->e22 = B * e21 + (1.0f + A) * m->e22;
}


static bool _computeTransformMatrix(LottieEvalRuntime* rt, float frameNo, LottieTransform* transform, LottieExpression* exp, bool autoOrient, Matrix& matrix)
{
    tvg::identity(&matrix);
    if (!transform) return true;

    // Active transform properties use their pre-expression base values to break
    // self/parent expression cycles; other transform expressions are resolved here.
    auto value = [&](LottieProperty* prop) { return _propertyValue(rt, frameNo, prop, exp, BasePolicy::Any); };
    jerry_value_t posValue = jerry_undefined();
    if (!transform->coords) posValue = value(&transform->position);
    Point position;
    if (transform->coords) {
        auto x = value(&transform->coords->x);
        auto y = value(&transform->coords->y);
        position = {_number(x), _number(y)};
        jerry_value_free(x);
        jerry_value_free(y);
    } else {
        position = _point2d(posValue);
        jerry_value_free(posValue);
    }
    translate(&matrix, position);

    float angle = autoOrient ? transform->position.angle(frameNo) : 0.0f;
    if (transform->ddd) {
        _dimension3dValues(rt, frameNo, transform, exp, matrix, angle);
    } else {
        auto rotValue = value(&transform->rotation);
        auto degree = _number(rotValue) + angle;
        jerry_value_free(rotValue);
        if (degree != 0.0f) {
            auto radian = deg2rad(degree);
            matrix.e11 = cosf(radian);
            matrix.e12 = -sinf(radian);
            matrix.e21 = sinf(radian);
            matrix.e22 = cosf(radian);
        }
    }

    auto skewValue = value(&transform->skewAngle);
    auto skewAngle = _number(skewValue);
    jerry_value_free(skewValue);
    if (skewAngle != 0.0f) {
        skewAngle = fmod(skewAngle, 180.0f);
        if (fabsf(skewAngle - 90.0f) < 0.01f || fabsf(skewAngle + 90.0f) < 0.01f) {
            if (auto call = rt->current()) {
                if (call->fatalReason == EvalReason::None) call->fatalReason = EvalReason::InvalidMatrix;
            }
            return false;
        }
        auto axisValue = value(&transform->skewAxis);
        _skewMatrix(&matrix, skewAngle, _number(axisValue));
        jerry_value_free(axisValue);
    }

    auto scaleValue = value(&transform->scale);
    auto scale = _point2d(scaleValue);
    jerry_value_free(scaleValue);
    scaleR(&matrix, scale * 0.01f);

    auto anchorValue = value(&transform->anchor);
    auto anchor = _point2d(anchorValue);
    jerry_value_free(anchorValue);
    translateR(&matrix, -anchor);

    return true;
}


bool _tvgLottieLayerMatrix(LottieEvalRuntime* rt, LottieLayer* layer, float frameNo, Matrix& matrix)
{
    if (!layer) return false;
    int depth = 0;
    LottieLayer* current = layer;
    Matrix result;
    tvg::identity(&result);
    // The chain is built bottom-up: identity -> own -> parent... or parent * own.
    // Compute recursively to preserve tvg::Matrix multiplication order.
    Matrix stackMatrix;
    tvg::identity(&stackMatrix);
    LottieLayer* chain[128];
    int count = 0;
    while (current) {
        if (count >= 128) {
            if (auto call = rt->current()) {
                if (call->fatalReason == EvalReason::None) call->fatalReason = EvalReason::DependencyCycle;
            }
            return false;
        }
        for (int i = 0; i < count; ++i) {
            if (chain[i] == current) {
                if (auto call = rt->current()) {
                    if (call->fatalReason == EvalReason::None) call->fatalReason = EvalReason::DependencyCycle;
                }
                return false;
            }
        }
        chain[count++] = current;
        current = current->parent;
    }

    for (int i = count - 1; i >= 0; --i) {
        auto item = chain[i];
        Matrix own;
        if (!_computeTransformMatrix(rt, frameNo, item->transform, rt->current() ? rt->current()->exp : nullptr, item->autoOrient, own)) return false;
        if (i == count - 1) result = own;
        else result = result * own;
    }
    matrix = result;
    (void)depth;
    return true;
}


static void _buildMath(jerry_value_t context)
{
    auto neg = jerry_function_external([](const jerry_call_info_t*, const jerry_value_t args[], jerry_length_t count) {
        return count ? _muldiv(args[0], -1.0f) : jerry_undefined();
    });
    jerry_object_set_sz(context, "$bm_neg", neg);
    jerry_value_free(neg);

    auto bm_mul = jerry_function_external(_mul);
    jerry_object_set_sz(context, "$bm_mul", bm_mul);
    jerry_value_free(bm_mul);

    auto bm_sum = jerry_function_external(_add);
    jerry_object_set_sz(context, "$bm_sum", bm_sum);
    jerry_value_free(bm_sum);

    auto bm_add = jerry_function_external(_add);
    jerry_object_set_sz(context, "$bm_add", bm_add);
    jerry_value_free(bm_add);

    auto bm_sub = jerry_function_external(_sub);
    jerry_object_set_sz(context, "$bm_sub", bm_sub);
    jerry_value_free(bm_sub);

    auto bm_div = jerry_function_external(_div);
    jerry_object_set_sz(context, "$bm_div", bm_div);
    jerry_value_free(bm_div);

    auto bm_mod = jerry_function_external(_mod);
    jerry_object_set_sz(context, "$bm_mod", bm_mod);
    jerry_value_free(bm_mod);

    auto mul = jerry_function_external(_mul);
    jerry_object_set_sz(context, "mul", mul);
    jerry_value_free(mul);

    auto sum = jerry_function_external(_add);
    jerry_object_set_sz(context, "sum", sum);
    jerry_value_free(sum);

    auto add = jerry_function_external(_add);
    jerry_object_set_sz(context, "add", add);
    jerry_value_free(add);

    auto sub = jerry_function_external(_sub);
    jerry_object_set_sz(context, "sub", sub);
    jerry_value_free(sub);

    auto div = jerry_function_external(_div);
    jerry_object_set_sz(context, "div", div);
    jerry_value_free(div);

    auto mod = jerry_function_external(_mod);
    jerry_object_set_sz(context, "mod", mod);
    jerry_value_free(mod);

    auto clamp = jerry_function_external(_clamp);
    jerry_object_set_sz(context, "clamp", clamp);
    jerry_value_free(clamp);

    auto dot = jerry_function_external(_dot);
    jerry_object_set_sz(context, "dot", dot);
    jerry_value_free(dot);

    auto cross = jerry_function_external(_cross);
    jerry_object_set_sz(context, "cross", cross);
    jerry_value_free(cross);

    auto normalize = jerry_function_external(_normalize);
    jerry_object_set_sz(context, "normalize", normalize);
    jerry_value_free(normalize);

    auto length = jerry_function_external(_length);
    jerry_object_set_sz(context, "length", length);
    jerry_value_free(length);

    auto random = jerry_function_external(_random);
    jerry_object_set_sz(context, "random", random);
    jerry_value_free(random);

    auto deg2rad = jerry_function_external(_deg2rad);
    jerry_object_set_sz(context, "degreesToRadians", deg2rad);
    jerry_value_free(deg2rad);

    auto rad2deg = jerry_function_external(_rad2deg);
    jerry_object_set_sz(context, "radiansToDegrees", rad2deg);
    jerry_value_free(rad2deg);

    auto linear = jerry_function_external(_linear);
    jerry_object_set_sz(context, "linear", linear);
    jerry_value_free(linear);

    auto ease = jerry_function_external(_ease);
    jerry_object_set_sz(context, "ease", ease);
    jerry_value_free(ease);

    auto easeIn = jerry_function_external(_easeIn);
    jerry_object_set_sz(context, "easeIn", easeIn);
    jerry_value_free(easeIn);

    auto easeOut = jerry_function_external(_easeOut);
    jerry_object_set_sz(context, "easeOut", easeOut);
    jerry_value_free(easeOut);
}


/************************************************************************/
/* External Class Implementation                                        */
/************************************************************************/

LottieExpressions* LottieExpressions::instance()
{
    ScopedLock lock(_lockKey);
    if (!_exps) _exps = new LottieExpressions;
    ++_refCnt;
    return _exps;
}


void LottieExpressions::retrieve(LottieExpressions* instance)
{
    if (!instance) return;

    ScopedLock lock(_lockKey);
    if (--_refCnt == 0) {
        delete(instance);
        _exps = nullptr;
    }
}


static bool _isSpaceChar(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}


static void _skipSpaces(const char*& p)
{
    while (_isSpaceChar(*p)) ++p;
}


static bool _startsWith(const char*& p, const char* literal)
{
    auto len = strlen(literal);
    if (strncmp(p, literal, len)) return false;
    p += len;
    return true;
}


static bool _parseQuotedString(const char*& p, const char*& content, size_t& len, bool strict)
{
    auto quote = *p;
    if (quote != '\'' && quote != '"') return false;
    ++p;
    content = p;
    while (*p && *p != quote) {
        if (*p == '\n' || *p == '\r') return false;
        if (*p == '\\') {
            if (strict) return false;
            ++p;
            if (!*p || *p == '\n' || *p == '\r') return false;
        }
        ++p;
    }
    if (*p != quote) return false;
    len = size_t(p - content);
    ++p;
    return true;
}


//Matches exactly: var $bm_rt; $bm_rt = comp('NAME').layer('...').effect('...')('ADBE Color Control-0001');
static bool _matchStaticColorTemplate(const char* code, const char*& compName, size_t& compLen)
{
    if (!code) return false;
    const char* p = code;
    _skipSpaces(p);
    if (!_startsWith(p, "var")) return false;
    auto before = p;
    _skipSpaces(p);
    if (p == before) return false;
    if (!_startsWith(p, "$bm_rt")) return false;
    _skipSpaces(p);
    if (*p != ';') return false;
    ++p;
    _skipSpaces(p);
    if (!_startsWith(p, "$bm_rt")) return false;
    _skipSpaces(p);
    if (*p != '=') return false;
    ++p;
    _skipSpaces(p);
    if (!_startsWith(p, "comp")) return false;
    _skipSpaces(p);
    if (*p != '(') return false;
    ++p;
    _skipSpaces(p);
    const char* name = nullptr;
    size_t nameLen = 0;
    //NAME must not contain quotes, backslashes or newlines.
    if (!_parseQuotedString(p, name, nameLen, true) || nameLen == 0) return false;
    _skipSpaces(p);
    if (*p != ')') return false;
    ++p;
    _skipSpaces(p);
    if (*p != '.') return false;
    ++p;
    _skipSpaces(p);
    if (!_startsWith(p, "layer")) return false;
    _skipSpaces(p);
    if (*p != '(') return false;
    ++p;
    _skipSpaces(p);
    const char* tmp = nullptr;
    size_t tmpLen = 0;
    if (!_parseQuotedString(p, tmp, tmpLen, false)) return false;
    _skipSpaces(p);
    if (*p != ')') return false;
    ++p;
    _skipSpaces(p);
    if (*p != '.') return false;
    ++p;
    _skipSpaces(p);
    if (!_startsWith(p, "effect")) return false;
    _skipSpaces(p);
    if (*p != '(') return false;
    ++p;
    _skipSpaces(p);
    if (!_parseQuotedString(p, tmp, tmpLen, false)) return false;
    _skipSpaces(p);
    if (*p != ')') return false;
    ++p;
    _skipSpaces(p);
    if (*p != '(') return false;
    ++p;
    _skipSpaces(p);
    if (!_parseQuotedString(p, tmp, tmpLen, false)) return false;
    static const char control[] = "ADBE Color Control-0001";
    if (tmpLen != sizeof(control) - 1 || memcmp(tmp, control, tmpLen)) return false;
    _skipSpaces(p);
    if (*p != ')') return false;
    ++p;
    _skipSpaces(p);
    if (*p != ';') return false;
    ++p;
    _skipSpaces(p);
    if (*p != '\0') return false;
    compName = name;
    compLen = nameLen;
    return true;
}


static bool _sameCompName(const char* candidate, const char* name, size_t len)
{
    return candidate && strlen(candidate) == len && !memcmp(candidate, name, len);
}


static bool _compositionExists(LottieComposition* comp, const char* name, size_t len)
{
    if (!comp) return true;
    if (_sameCompName(comp->name, name, len)) return true;
    if (comp->root && _sameCompName(comp->root->name, name, len)) return true;
    auto id = djb2Encode(name);
    for (auto obj : comp->assets) {
        if (!obj || obj->type != LottieObject::Composition) continue;
        if (obj->id == id || _sameCompName(obj->name, name, len)) return true;
    }
    return false;
}


static bool _staticColorFallbackValue(LottieComposition* comp, LottieExpression* exp, float frameNo, jerry_value_t& out)
{
    if (!comp || !comp->staticColorFallback || !exp || !exp->property) return false;
    auto property = exp->property;
    if (property->type != LottieProperty::Type::Color) return false;
    auto color = static_cast<LottieColor*>(property);
    if (color->frames) return false;
    const char* name = nullptr;
    size_t len = 0;
    if (!_matchStaticColorTemplate(exp->code, name, len) || len >= 256) return false;
    char buf[256];
    memcpy(buf, name, len);
    buf[len] = '\0';
    if (_compositionExists(comp, buf, len)) return false;
    comp->staticColorUsed = true;
    out = _color((*color)(frameNo));
    return true;
}


const jerry_object_native_info_t LottieExpressions::pathTag{};


LottieExpressions::Evaluation::Evaluation(LottieExpressions& engine, float frameNo, LottieExpression* exp) : exp(exp)
{
    auto rt = _currentRuntime;
    if (!rt) {
        rt = new LottieEvalRuntime(&engine, exp->comp, frameNo);
        _currentRuntime = rt;
        owner = true;
    }
    runtime = rt;

    if (rt->calls.empty()) {
        rt->remaining = 4096;
        rt->exhausted = false;
    }

    auto call = new CallState;
    call->exp = exp;
    call->frameNo = frameNo;
    call->ctxHash = _contextHash(rt, exp, frameNo);
    _snapshotGlobals(rt, call);
    rt->calls.push(call);
    state = call;

    if (_isActive(rt, exp->comp, exp->property, frameNo)) {
        call->fatalReason = EvalReason::DependencyCycle;
        value = jerry_undefined();
        return;
    }

    if (_staticColorFallbackValue(exp->comp, exp, frameNo, value)) {
        return;
    }

    uint32_t slot = 0;
    if (_cacheFind(rt, exp->comp, exp->property, frameNo, call->ctxHash, slot)) {
        value = jerry_object_get_index(rt->cacheHolder, slot);
        call->fromCache = true;
        return;
    }

    rt->active.push({exp->comp, exp->property, frameNo});
    call->active = true;
    randomState = djb2Encode(exp->code) ^ uint32_t(exp->layer->ix) ^ exp->property->ix;
    uint32_t bits;
    memcpy(&bits, &frameNo, sizeof(bits));
    randomState ^= bits;

    value = _evaluateRange(rt, frameNo, exp);

    rt->active.pop();
    call->active = false;
}


bool LottieExpressions::Evaluation::numbers(float* out, unsigned min, unsigned max)
{
    auto call = static_cast<CallState*>(state);
    auto mismatch = [&]() {
        if (call && call->reason == EvalReason::None && !call->exception && call->fatalReason == EvalReason::None) {
            call->reason = EvalReason::TypeMismatch;
        }
        return false;
    };

    if (min == 1 && jerry_value_is_number(value)) {
        out[0] = jerry_value_as_number(value);
        return std::isfinite(out[0]) ? true : mismatch();
    }
    if (!jerry_value_is_object(value)) return mismatch();
    for (unsigned i = 0; i <= max; ++i) {
        auto item = jerry_object_get_index(value, i);
        auto end = jerry_value_is_undefined(item);
        auto number = jerry_value_is_number(item);
        if (number && i < max) out[i] = jerry_value_as_number(item);
        jerry_value_free(item);
        if (end) return i >= min ? true : mismatch();
        if (!number || i == max || !std::isfinite(out[i])) return mismatch();
    }
    return mismatch();
}


bool LottieExpressions::Evaluation::accept()
{
    auto rt = runtime;
    auto call = static_cast<CallState*>(state);
    if (call && call->fatalReason != EvalReason::None) return false;
    valid = true;
    if (rt && call && call->cacheable && exp && exp->property && !call->fromCache && !call->exception &&
        call->fatalReason == EvalReason::None) {
        if (rt->nextSlot < 65536) {
            jerry_object_set_index(rt->cacheHolder, rt->nextSlot, value);
            rt->cache.push({exp->comp, exp->property, call->frameNo, call->ctxHash, rt->nextSlot});
            ++rt->nextSlot;
        }
    }
    return true;
}


jerry_value_t LottieExpressions::Evaluation::take()
{
    auto ret = value;
    value = jerry_undefined();
    return ret;
}


LottieExpressions::Evaluation::~Evaluation()
{
    auto rt = runtime;
    auto call = static_cast<CallState*>(state);
    if (!valid) {
        using Issue = LottieComposition::Issue;
        auto comp = exp ? exp->comp : (rt ? rt->frameComp : nullptr);
        Issue issue = Issue::ExpressionError;
        if (comp && comp->cancelled && comp->cancelled->load()) issue = Issue::Cancelled;
        else if ((rt && rt->exhausted) || (call && call->fatalReason == EvalReason::BudgetExceeded)) issue = Issue::BudgetExceeded;
        else if (call) {
            auto reason = call->fatalReason != EvalReason::None ? call->fatalReason : call->reason;
            switch (reason) {
                case EvalReason::MissingMember: issue = Issue::MissingMember; break;
                case EvalReason::TypeMismatch: issue = Issue::TypeMismatch; break;
                case EvalReason::DependencyCycle: issue = Issue::DependencyCycle; break;
                case EvalReason::BudgetExceeded: issue = Issue::BudgetExceeded; break;
                case EvalReason::Cancelled: issue = Issue::Cancelled; break;
                default: issue = Issue::ExpressionError; break;
            }
        }
        if (comp && exp && exp->layer && exp->property) {
            comp->report(issue, exp->layer, exp->property->ix, static_cast<int>(exp->property->type));
        }
    }
    if (rt && call) {
        _restoreGlobals(rt, call);
        rt->calls.pop();
        delete call;
    }
    if (!jerry_value_is_undefined(value)) jerry_value_free(value);
    if (owner) {
        _currentRuntime = nullptr;
        delete rt;
    }
}


LottieExpressions::Frame::Frame(LottieExpressions* engine, LottieComposition* comp, float frameNo)
{
    this->engine = engine;
    if (!engine) return;
    // A nested frame borrows the current runtime. Only its creator owns cleanup.
    if (_currentRuntime) return;
    runtime = new LottieEvalRuntime(engine, comp, frameNo);
    _currentRuntime = runtime;
}


LottieExpressions::Frame::~Frame()
{
    if (!engine || !runtime) return;
    if (_currentRuntime == runtime) {
        _currentRuntime = nullptr;
        delete runtime;
    }
}


LottieExpressions::LottieExpressions()
{
    //build magic string arrays from the magic pool
    if (!_magicStrings[0]) {
        auto p = _magicPool;
        for (uint32_t i = 0; i < MAGIC_STRING_COUNT; ++i) {
            _magicStrings[i] = (const jerry_char_t*)p;
            p += _magicLengths[i];
        }
    }
}

#endif // THORVG_LOTTIE_EXPRESSIONS_SUPPORT
