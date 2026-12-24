/*
 * Copyright (c) 2026 ThorVG project. All rights reserved.
 * SPDX-License-Identifier: MIT
 */

#include "config.h"
#include <thorvg.h>
#ifdef THORVG_LOTTIE_LOADER_SUPPORT
    #include <thorvg_lottie.h>
#endif
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "testFramework.h"

using namespace tvg;
using namespace std;

#ifdef THORVG_LOTTIE_LOADER_SUPPORT
#ifdef THORVG_LOTTIE_EXPRESSIONS_SUPPORT

namespace {

string EscapeJson(const string& in)
{
    string out;
    out.reserve(in.size() + 16);
    for (auto c : in) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out += c; break;
        }
    }
    return out;
}

string SolidDoc(const string& positionExpr, const string& opacityExpr = "", int w = 96, int h = 96, int sw = 10, int sh = 10, const string& color = "#ff0000")
{
    auto pos = positionExpr.empty() ? string() : string(R"(,"x":")") + EscapeJson(positionExpr) + "\"";
    auto op = opacityExpr.empty() ? string() : string(R"(,"x":")") + EscapeJson(opacityExpr) + "\"";
    auto position = positionExpr.empty() ? string("[50,50]") : string("[0,0]");
    return "{\"v\":\"5.7.0\",\"w\":" + to_string(w) + ",\"h\":" + to_string(h) + ",\"fr\":10,\"ip\":0,\"op\":10,\"layers\":[{\"ty\":1,\"ind\":1,\"ip\":0,\"op\":10,\"ks\":{\"o\":{\"a\":0,\"k\":100,\"ix\":11" + op + "},\"r\":{\"a\":0,\"k\":0,\"ix\":10},\"p\":{\"a\":0,\"k\":" + position + ",\"ix\":2" + pos + "},\"a\":{\"a\":0,\"k\":[0,0],\"ix\":1},\"s\":{\"a\":0,\"k\":[100,100],\"ix\":6}},\"sw\":" + to_string(sw) + ",\"sh\":" + to_string(sh) + ",\"sc\":\"" + color + "\",\"st\":0,\"bm\":0}]}";
}

struct Raster
{
    int w, h;
    vector<uint32_t> px;
};

bool Render(const string& json, float frame, int w, int h, Raster& out, vector<LottieAnimation::Diagnostic>& diags, bool fallback = false, bool* used = nullptr)
{
    diags.clear();
    out = {w, h, vector<uint32_t>(size_t(w) * h)};
    auto animation = unique_ptr<LottieAnimation>(LottieAnimation::gen());
    if (!animation) return false;
    auto picture = animation->picture();
    if (!picture || picture->load(json.data(), uint32_t(json.size()), "lot", nullptr, true) != Result::Success) return false;
    if (fallback && animation->staticColorFallback(true) != Result::Success) return false;
    auto canvas = unique_ptr<SwCanvas>(SwCanvas::gen());
    if (!canvas || canvas->target(out.px.data(), w, w, h, ColorSpace::ABGR8888) != Result::Success) return false;
    if (canvas->add(picture) != Result::Success) return false;
    if (animation->frame(frame) == Result::Unknown) return false;
    if (canvas->update() != Result::Success || canvas->draw(true) != Result::Success || canvas->sync() != Result::Success) return false;
    LottieAnimation::Diagnostic d;
    for (unsigned i = 0; animation->diagnostic(i, d); ++i) diags.push_back(d);
    if (used) *used = animation->staticColorUsed();
    return true;
}

int FirstOpaqueX(const Raster& r)
{
    for (int y = 0; y < r.h; ++y) for (int x = 0; x < r.w; ++x) {
        if (r.px[size_t(y) * r.w + x] >> 24) return x;
    }
    return -1;
}

int OpaqueCount(const Raster& r)
{
    int count = 0;
    for (auto p : r.px) if (p >> 24) ++count;
    return count;
}

bool HasIssue(const vector<LottieAnimation::Diagnostic>& diags, LottieAnimation::Issue code)
{
    for (auto& d : diags) if (d.code == code) return true;
    return false;
}

string CustomEffectDoc(const string& opacityExpr, const string& effectProps)
{
    return "{\"v\":\"5.7.0\",\"w\":100,\"h\":100,\"fr\":10,\"ip\":0,\"op\":10,\"layers\":[{\"ty\":1,\"ind\":1,\"ip\":0,\"op\":10,"
           "\"ks\":{\"o\":{\"a\":0,\"k\":100,\"ix\":11,\"x\":\"" + EscapeJson(opacityExpr) + "\"},\"r\":{\"a\":0,\"k\":0,\"ix\":10},"
           "\"p\":{\"a\":0,\"k\":[50,50],\"ix\":2},\"a\":{\"a\":0,\"k\":[0,0],\"ix\":1},\"s\":{\"a\":0,\"k\":[100,100],\"ix\":6}},"
           "\"sw\":10,\"sh\":10,\"sc\":\"#ff0000\",\"st\":0,\"bm\":0,\"ef\":[{\"ty\":5,\"nm\":\"Control\",\"mn\":\"P.Control\",\"ix\":1,\"en\":1,\"ef\":[" + effectProps + "]}]}]}";
}

string FloatEffect(const char* name, const char* match, int ix, const string& expr = "")
{
    auto x = expr.empty() ? string() : string(R"(,"x":")") + EscapeJson(expr) + "\"";
    return "{\"ty\":0,\"nm\":\"" + string(name) + "\",\"mn\":\"" + string(match) + "\",\"ix\":" + to_string(ix) + ",\"v\":{\"a\":0,\"k\":0,\"ix\":" + to_string(ix) + x + "}}";
}

string ShapeDoc(const string& pathExpr = "", const string& colorExpr = "")
{
    auto path = string(R"({"i":[[0,0],[0,0],[0,0],[0,0]],"o":[[0,0],[0,0],[0,0],[0,0]],"v":[[8,8],[48,8],[48,28],[8,28]],"c":true})");
    auto pathX = pathExpr.empty() ? string() : string(R"(,"x":")") + EscapeJson(pathExpr) + "\"";
    auto colorX = colorExpr.empty() ? string() : string(R"(,"x":")") + EscapeJson(colorExpr) + "\"";
    return "{\"v\":\"5.7.0\",\"w\":96,\"h\":96,\"fr\":10,\"ip\":0,\"op\":10,\"layers\":[{\"ty\":4,\"ind\":1,\"ip\":0,\"op\":10,"
           "\"ks\":{\"o\":{\"a\":0,\"k\":100,\"ix\":11},\"r\":{\"a\":0,\"k\":0,\"ix\":10},\"p\":{\"a\":0,\"k\":[0,0],\"ix\":2},"
           "\"a\":{\"a\":0,\"k\":[0,0],\"ix\":1},\"s\":{\"a\":0,\"k\":[100,100],\"ix\":6}},\"shapes\":[{\"ty\":\"gr\",\"nm\":\"G\",\"it\":["
           "{\"ty\":\"sh\",\"nm\":\"P\",\"ks\":{\"k\":" + path + pathX + "}},"
           "{\"ty\":\"fl\",\"nm\":\"F\",\"c\":{\"a\":0,\"k\":[0,1,0,1]" + colorX + "},\"o\":{\"a\":0,\"k\":100},\"r\":1},"
           "{\"ty\":\"tr\",\"p\":{\"a\":0,\"k\":[0,0]},\"a\":{\"a\":0,\"k\":[0,0]},\"s\":{\"a\":0,\"k\":[100,100]},\"r\":{\"a\":0,\"k\":0},\"o\":{\"a\":0,\"k\":100}}"
           "]}]}]}";
}

const char kHiddenControllers[] = R"TVGJSON({"v": "5.7.0", "w": 100, "h": 100, "fr": 10, "ip": 0, "op": 10, "layers": [{"ddd": 0, "ind": 999, "ty": 1, "nm": "Check", "sr": 1, "ks": {"o": {"a": 0, "k": 100, "ix": 11, "x": "\nvar rig=thisComp.layer('Rig');\nvar ok = rig(2)('Admin')(2)('A')(2)(1)._name == 'Rig::Wrist';\nok = ok && rig(2)('Admin')(2)('B')(2)(1)._name == 'Rig::Shoulder';\nvar arc=rig(2)('Admin')(2)('ArcMath');\nok = ok && arc(2)(1)(6) == 50;\nvar an=arc('ADBE Vector Transform Group')('Anchor Point');\nok = ok && Math.abs(an[0]+42)<0.001 && Math.abs(an[1])<0.001;\nvar ctrl=thisComp.layer('Wrist')(4)('RubberHose 2');\nvar a=ctrl('A'), b=ctrl('B');\nok = ok && Math.abs(a[0]-40)<0.001 && Math.abs(a[1]-10)<0.001;\nok = ok && Math.abs(b[0]-32.5)<0.001 && Math.abs(b[1]-10)<0.001;\nok = ok && Math.abs(ctrl('Outer Radius')-5.3033)<0.01;\nok = ok && thisComp.layer('Shoulder').parent('ADBE Transform Group')('ADBE Scale')[0] == 250;\nok = ok && thisComp.layer('Shoulder').parent.rotation == 0;\nok = ok && thisComp.layer('Shoulder').hasParent;\nok = ok && ctrl('Parent Scale') == 1;\n$bm_rt = ok ? 100 : 0;\n"}, "r": {"a": 0, "k": 0, "ix": 10}, "p": {"a": 0, "k": [50, 50], "ix": 2}, "a": {"a": 0, "k": [0, 0], "ix": 1}, "s": {"a": 0, "k": [100, 100], "ix": 6}}, "ao": 0, "sw": 10, "sh": 10, "sc": "#ff0000", "ip": 0, "op": 10, "st": 0, "bm": 0}, {"ddd": 0, "ind": 1, "ty": 4, "nm": "Rig", "sr": 1, "ks": {"o": {"a": 0, "k": 100, "ix": 11}, "r": {"a": 0, "k": 0, "ix": 10}, "p": {"a": 0, "k": [0, 0], "ix": 2}, "a": {"a": 0, "k": [0, 0], "ix": 1}, "s": {"a": 0, "k": [100, 100], "ix": 6}}, "ao": 0, "shapes": [{"ty": "gr", "nm": "Style", "mn": "ADBE Vector Group", "ix": 1, "hd": false, "it": [{"ty": "rc", "nm": "Box", "ix": 1, "s": {"a": 0, "k": [4, 4], "ix": 2}, "p": {"a": 0, "k": [10, 10], "ix": 3}, "r": {"a": 0, "k": 0, "ix": 4}}, {"ty": "tr", "nm": "Transform", "p": {"a": 0, "k": [0, 0], "ix": 2}, "a": {"a": 0, "k": [0, 0], "ix": 1}, "s": {"a": 0, "k": [100, 100], "ix": 3}, "r": {"a": 0, "k": 0, "ix": 6}, "o": {"a": 0, "k": 100, "ix": 7}}]}, {"ty": "gr", "nm": "Admin", "mn": "ADBE Vector Group", "ix": 2, "hd": false, "it": [{"ty": "gr", "nm": "A", "mn": "ADBE Vector Group", "ix": 1, "hd": false, "it": [{"ty": "gr", "nm": "Rig::Wrist", "mn": "ADBE Vector Group", "ix": 1, "hd": true, "it": [{"ty": "tr", "nm": "Transform", "p": {"a": 0, "k": [0, 0], "ix": 2}, "a": {"a": 0, "k": [0, 0], "ix": 1}, "s": {"a": 0, "k": [100, 100], "ix": 3}, "r": {"a": 0, "k": 0, "ix": 6}, "o": {"a": 0, "k": 100, "ix": 7}}]}, {"ty": "tr", "nm": "Transform", "p": {"a": 0, "k": [0, 0], "ix": 2}, "a": {"a": 0, "k": [0, 0], "ix": 1}, "s": {"a": 0, "k": [100, 100], "ix": 3}, "r": {"a": 0, "k": 0, "ix": 6}, "o": {"a": 0, "k": 100, "ix": 7}}]}, {"ty": "gr", "nm": "B", "mn": "ADBE Vector Group", "ix": 2, "hd": false, "it": [{"ty": "gr", "nm": "Rig::Shoulder", "mn": "ADBE Vector Group", "ix": 1, "hd": true, "it": [{"ty": "tr", "nm": "Transform", "p": {"a": 0, "k": [0, 0], "ix": 2}, "a": {"a": 0, "k": [0, 0], "ix": 1}, "s": {"a": 0, "k": [100, 100], "ix": 3}, "r": {"a": 0, "k": 0, "ix": 6}, "o": {"a": 0, "k": 100, "ix": 7}}]}, {"ty": "tr", "nm": "Transform", "p": {"a": 0, "k": [0, 0], "ix": 2}, "a": {"a": 0, "k": [0, 0], "ix": 1}, "s": {"a": 0, "k": [100, 100], "ix": 3}, "r": {"a": 0, "k": 0, "ix": 6}, "o": {"a": 0, "k": 100, "ix": 7}}]}, {"ty": "gr", "nm": "ArcMath", "mn": "ADBE Vector Group", "ix": 4, "hd": true, "it": [{"ty": "sr", "nm": "LineForCurve", "mn": "ADBE Vector Shape - Star", "ix": 1, "pt": {"a": 0, "k": 4, "ix": 3}, "p": {"a": 0, "k": [0, 0], "ix": 4}, "r": {"a": 0, "k": 0, "ix": 5}, "ir": {"a": 0, "k": 0, "ix": 6, "x": "var $bm_rt = (thisProperty.propertyIndex == 6 && thisProperty.propertyGroup(1).propertyIndex == 1) ? 50 : 0;"}, "or": {"a": 0, "k": 42, "ix": 7}, "is": {"a": 0, "k": 0, "ix": 8}, "os": {"a": 0, "k": 0, "ix": 9}}, {"ty": "tr", "nm": "Transform", "p": {"a": 0, "k": [0, 0], "ix": 2}, "a": {"a": 0, "k": [0, 0], "ix": 1, "x": "var s=thisProperty.propertyGroup(2)(2)(1)(7); $bm_rt=[-s,0];"}, "s": {"a": 0, "k": [100, 100], "ix": 3}, "r": {"a": 0, "k": 0, "ix": 6}, "o": {"a": 0, "k": 100, "ix": 7}}]}, {"ty": "tr", "nm": "Transform", "p": {"a": 0, "k": [0, 0], "ix": 2}, "a": {"a": 0, "k": [0, 0], "ix": 1}, "s": {"a": 0, "k": [100, 100], "ix": 3}, "r": {"a": 0, "k": 0, "ix": 6}, "o": {"a": 0, "k": 100, "ix": 7}}]}], "ip": 0, "op": 10, "st": 0, "bm": 0, "hd": true}, {"ddd": 0, "ind": 4, "ty": 1, "nm": "Wrist", "sr": 1, "ks": {"o": {"a": 0, "k": 100, "ix": 11}, "r": {"a": 0, "k": 0, "ix": 10}, "p": {"a": 0, "k": [40, 10], "ix": 2}, "a": {"a": 0, "k": [0, 0], "ix": 1}, "s": {"a": 0, "k": [100, 100], "ix": 6}}, "ao": 0, "sw": 1, "sh": 1, "sc": "#ff0000", "ip": 0, "op": 10, "st": 0, "bm": 0, "hd": true, "ef": [{"ty": 5, "nm": "RubberHose 2", "np": 4, "mn": "ADBE Effect", "ix": 1, "en": 1, "ef": [{"ty": 3, "nm": "A", "mn": "P.A", "ix": 8, "v": {"a": 0, "k": [0, 0], "ix": 8, "x": "var $bm_rt = thisLayer.toComp([0,0,0]);"}}, {"ty": 3, "nm": "B", "mn": "P.B", "ix": 9, "v": {"a": 0, "k": [0, 0], "ix": 9, "x": "var $bm_rt = thisComp.layer('Shoulder').toComp([0,0,0]);"}}, {"ty": 0, "nm": "Outer Radius", "mn": "P.O", "ix": 10, "v": {"a": 0, "k": 0, "ix": 10, "x": "var a=thisLayer(4)('RubberHose 2')('A'); var b=thisLayer(4)('RubberHose 2')('B'); var $bm_rt=length(a,b)*Math.sin(Math.PI/4);"}}, {"ty": 0, "nm": "Parent Scale", "mn": "P.PS", "ix": 15, "v": {"a": 0, "k": 0, "ix": 15, "x": "var sFactor=1; var layerChain='thisLayer'; while(eval([layerChain][0]).hasParent){ layerChain=$bm_sum(layerChain,'.parent'); sFactor = $bm_mul(sFactor, $bm_div(eval(layerChain)('ADBE Transform Group')('ADBE Scale')[0], 100)); } $bm_rt=sFactor;"}}]}]}, {"ddd": 0, "ind": 5, "ty": 1, "nm": "Shoulder", "sr": 1, "ks": {"o": {"a": 0, "k": 100, "ix": 11}, "r": {"a": 0, "k": 0, "ix": 10}, "p": {"a": 0, "k": [13, 4], "ix": 2}, "a": {"a": 0, "k": [0, 0], "ix": 1}, "s": {"a": 0, "k": [100, 100], "ix": 6}}, "ao": 0, "sw": 1, "sh": 1, "sc": "#00ff00", "ip": 0, "op": 10, "st": 0, "bm": 0, "hd": true, "parent": 3}, {"ddd": 0, "ind": 3, "ty": 3, "nm": "Parent", "sr": 1, "ks": {"o": {"a": 0, "k": 100, "ix": 11}, "r": {"a": 0, "k": 0, "ix": 10}, "p": {"a": 0, "k": [0, 0], "ix": 2}, "a": {"a": 0, "k": [0, 0], "ix": 1}, "s": {"a": 0, "k": [250, 250], "ix": 6}}, "ao": 0, "ip": 0, "op": 10, "st": 0, "bm": 0}]})TVGJSON";

} // namespace

TEST_CASE("Lottie Expressions Math And Bindings", "[tvgLottie]")
{
    REQUIRE(Initializer::init(0) == Result::Success);
    {
        struct Case { const char* expr; int x; };
        Case cases[] = {
            {"length([3,4])", 5},
            {"length([0,0],[3,4])", 5},
            {"typeof toComp === \"function\" ? 20 : 10", 20},
            {"typeof thisLayer.toComp === \"function\" ? 20 : 10", 20},
            {"typeof thisLayer.fromComp === \"function\" ? 20 : 10", 20},
            {"typeof thisLayer === \"function\" ? 20 : 10", 20},
            {"typeof thisProperty.propertyGroup(1).propertyIndex === \"number\" ? 20 : 10", 20},
            {"length([1,2,2])", 3},
            {"length([1,2,2],[1,2,5])", 3},
            {"length([3,4],[3,4])", 0},
            {"$bm_div([10,20,30],2)[2]", 15},
            {"$bm_div([10,20],2)[1]", 10},
            {"$bm_div(10,2)", 5},
        };
        for (auto& c : cases) {
            auto json = SolidDoc(string("var $bm_rt=[") + c.expr + ",8];");
            Raster shot;
            vector<LottieAnimation::Diagnostic> diags;
            REQUIRE(Render(json, 0, 96, 96, shot, diags));
            CHECK(diags.empty());
            CHECK(FirstOpaqueX(shot) == c.x);
        }

        // Invalid length must fail with a located type error instead of crashing.
        Raster shot;
        vector<LottieAnimation::Diagnostic> diags;
        auto badLength = SolidDoc("var $bm_rt=[length(\"bad\"),8];");
        REQUIRE(Render(badLength, 0, 96, 96, shot, diags));
        REQUIRE(!diags.empty());
        CHECK(HasIssue(diags, LottieAnimation::Issue::TypeMismatch));

        // Hidden layers must not contribute pixels even though they are retained for expressions.
        string hiddenDoc = "{\"v\":\"5.7.0\",\"w\":100,\"h\":100,\"fr\":10,\"ip\":0,\"op\":10,\"layers\":["
            "{\"ty\":1,\"ind\":1,\"ip\":0,\"op\":10,\"sw\":10,\"sh\":10,\"sc\":\"#00ff00\",\"ks\":{\"o\":{\"a\":0,\"k\":100},\"r\":{\"a\":0,\"k\":0},\"p\":{\"a\":0,\"k\":[20,20]},\"a\":{\"a\":0,\"k\":[0,0]},\"s\":{\"a\":0,\"k\":[100,100]}}},"
            "{\"ty\":1,\"ind\":2,\"ip\":0,\"op\":10,\"hd\":true,\"sw\":80,\"sh\":80,\"sc\":\"#0000ff\",\"ks\":{\"o\":{\"a\":0,\"k\":100},\"r\":{\"a\":0,\"k\":0},\"p\":{\"a\":0,\"k\":[0,0]},\"a\":{\"a\":0,\"k\":[0,0]},\"s\":{\"a\":0,\"k\":[100,100]}}}]}";
        diags.clear();
        REQUIRE(Render(hiddenDoc, 0, 100, 100, shot, diags));
        CHECK(diags.empty());
        CHECK(shot.px[size_t(25) * 100 + 25] == 0xff00ff00u);
        CHECK(OpaqueCount(shot) == 100);
    }
    REQUIRE(Initializer::term() == Result::Success);
}

TEST_CASE("Lottie Expressions Hidden Controllers And Property Groups", "[tvgLottie]")
{
    REQUIRE(Initializer::init(0) == Result::Success);
    {
        Raster shot;
        vector<LottieAnimation::Diagnostic> diags;
        REQUIRE(Render(kHiddenControllers, 0, 100, 100, shot, diags));
        CHECK(diags.empty());
        CHECK(shot.px[size_t(55) * 100 + 55] == 0xff0000ffu);
        CHECK(OpaqueCount(shot) == 100);
    }
    REQUIRE(Initializer::term() == Result::Success);
}

TEST_CASE("Lottie Expressions Cache And Diagnostics", "[tvgLottie]")
{
    REQUIRE(Initializer::init(0) == Result::Success);
    {
        auto countExpr = FloatEffect("C", "P.C", 1,
            "var $bm_rt = (typeof __tvgCount === 'undefined' ? (__tvgCount = 1) : (__tvgCount = __tvgCount + 1));");
        auto cacheDoc = CustomEffectDoc("var x=effect('Control')('C'); var y=effect('Control')('C'); var $bm_rt=(x==y)?100:0;", countExpr);
        Raster shot;
        vector<LottieAnimation::Diagnostic> diags;
        REQUIRE(Render(cacheDoc, 0, 100, 100, shot, diags));
        CHECK(diags.empty());
        CHECK(OpaqueCount(shot) == 100);

        auto a = FloatEffect("A", "P.A", 1, "var $bm_rt=effect('Control')('B');");
        auto b = FloatEffect("B", "P.B", 2, "var $bm_rt=effect('Control')('A');");
        auto cycleDoc = CustomEffectDoc("var $bm_rt=effect('Control')('A');", a + "," + b);
        REQUIRE(Render(cycleDoc, 0, 100, 100, shot, diags));
        CHECK(HasIssue(diags, LottieAnimation::Issue::DependencyCycle));

        auto missingDoc = SolidDoc("", "var $bm_rt=thisLayer(99)('nope');", 100, 100);
        REQUIRE(Render(missingDoc, 0, 100, 100, shot, diags));
        CHECK(HasIssue(diags, LottieAnimation::Issue::MissingMember));

        auto mismatchDoc = SolidDoc("", "var $bm_rt=thisLayer;", 100, 100);
        REQUIRE(Render(mismatchDoc, 0, 100, 100, shot, diags));
        CHECK(HasIssue(diags, LottieAnimation::Issue::TypeMismatch));

        auto budgetDoc = SolidDoc("", "var $bm_rt=100; while(true){}", 100, 100);
        REQUIRE(Render(budgetDoc, 0, 100, 100, shot, diags));
        CHECK(HasIssue(diags, LottieAnimation::Issue::BudgetExceeded));

        // A singular parent transform makes fromComp fail with a located diagnostic.
        string invalidMatrix = "{\"v\":\"5.7.0\",\"w\":100,\"h\":100,\"fr\":10,\"ip\":0,\"op\":10,\"layers\":["
            "{\"ty\":1,\"ind\":1,\"ip\":0,\"op\":10,\"sw\":10,\"sh\":10,\"sc\":\"#f00\",\"ks\":{\"o\":{\"a\":0,\"k\":100,\"x\":\"var $bm_rt=thisComp.layer('Child').fromComp([1,1])[0];\"},\"r\":{\"a\":0,\"k\":0},\"p\":{\"a\":0,\"k\":[50,50]},\"a\":{\"a\":0,\"k\":[0,0]},\"s\":{\"a\":0,\"k\":[100,100]}}},"
            "{\"ty\":3,\"ind\":2,\"ip\":0,\"op\":10,\"ks\":{\"o\":{\"a\":0,\"k\":100},\"r\":{\"a\":0,\"k\":0},\"p\":{\"a\":0,\"k\":[0,0]},\"a\":{\"a\":0,\"k\":[0,0]},\"s\":{\"a\":0,\"k\":[0,100]}}},"
            "{\"ty\":1,\"ind\":3,\"nm\":\"Child\",\"ip\":0,\"op\":10,\"hd\":true,\"parent\":2,\"sw\":10,\"sh\":10,\"sc\":\"#0f0\",\"ks\":{\"o\":{\"a\":0,\"k\":100},\"r\":{\"a\":0,\"k\":0},\"p\":{\"a\":0,\"k\":[0,0]},\"a\":{\"a\":0,\"k\":[0,0]},\"s\":{\"a\":0,\"k\":[100,100]}}}]}";
        REQUIRE(Render(invalidMatrix, 0, 100, 100, shot, diags));
        CHECK(HasIssue(diags, LottieAnimation::Issue::ExpressionError));
    }
    REQUIRE(Initializer::term() == Result::Success);
}

TEST_CASE("Lottie Expressions Reload", "[tvgLottie]")
{
    REQUIRE(Initializer::init(0) == Result::Success);
    {
        auto badDoc = SolidDoc("", "var $bm_rt=thisLayer(99)('nope');", 100, 100, 10, 10, "#0000ff");
        auto goodDoc = SolidDoc("", "", 100, 100, 10, 10, "#ff0000");
        LottieAnimation::Diagnostic d;
        {
            auto animation = unique_ptr<LottieAnimation>(LottieAnimation::gen());
            auto picture = animation->picture();
            vector<uint32_t> px(100 * 100);
            auto canvas = unique_ptr<SwCanvas>(SwCanvas::gen());
            REQUIRE(canvas->target(px.data(), 100, 100, 100, ColorSpace::ABGR8888) == Result::Success);
            REQUIRE(picture->load(badDoc.data(), uint32_t(badDoc.size()), "lot", nullptr, true) == Result::Success);
            REQUIRE(canvas->add(picture) == Result::Success);
            REQUIRE(animation->frame(0) != Result::Unknown);
            REQUIRE(canvas->update() == Result::Success);
            REQUIRE(canvas->draw(true) == Result::Success);
            REQUIRE(canvas->sync() == Result::Success);
            CHECK(animation->diagnostic(0, d));
            CHECK(d.code == LottieAnimation::Issue::MissingMember);
        }

        // A new source in the same process must not inherit diagnostics or cached values.
        Raster shot;
        vector<LottieAnimation::Diagnostic> diags;
        REQUIRE(Render(goodDoc, 0, 100, 100, shot, diags));
        CHECK(diags.empty());
        CHECK(shot.px[size_t(55) * 100 + 55] == 0xff0000ffu);
    }
    REQUIRE(Initializer::term() == Result::Success);
}

TEST_CASE("Lottie Expressions Cancellation", "[tvgLottie]")
{
    REQUIRE(Initializer::init(2) == Result::Success);
    {
        auto loopDoc = SolidDoc("var $bm_rt=[40,0]; if(time>0.3) while(true){}", "", 100, 100);
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto animation = unique_ptr<LottieAnimation>(LottieAnimation::gen());
            auto picture = animation->picture();
            REQUIRE(picture->load(loopDoc.data(), uint32_t(loopDoc.size()), "lot", nullptr, true) == Result::Success);
            animation->frame(5);
            std::thread cancel([&] {
                auto start = std::chrono::steady_clock::now();
                while (std::chrono::steady_clock::now() - start < std::chrono::microseconds(100)) std::this_thread::yield();
                animation->cancelExpressions();
            });
            LottieAnimation::Diagnostic d {};
            bool reported = animation->diagnostic(0, d);
            cancel.join();
            if (reported && d.code == LottieAnimation::Issue::Cancelled) {
                animation->frame(2);
                CHECK(!animation->diagnostic(0, d));
                return;
            }
        }
        FAIL("cancellation did not interrupt a looping expression");
    }
    REQUIRE(Initializer::term() == Result::Success);
}

TEST_CASE("Lottie Expressions Scalar Wiggle And Key Bounds", "[tvgLottie]")
{
    REQUIRE(Initializer::init(0) == Result::Success);
    {
        // 标量 wiggle 返回 number，线宽/透明度路径不能出现二维数组类型错配
        auto wiggleDoc = SolidDoc("", "var $bm_rt = 50 + wiggle(5, 20) - 100;", 96, 96);
        Raster a, b, zero, plain;
        vector<LottieAnimation::Diagnostic> diags;
        REQUIRE(Render(wiggleDoc, 0, 96, 96, a, diags));
        CHECK(diags.empty());
        REQUIRE(Render(wiggleDoc, 5, 96, 96, b, diags));
        CHECK(diags.empty());
        CHECK(a.px[55 * 96 + 55] != b.px[55 * 96 + 55]);
        REQUIRE(Render(wiggleDoc, 5, 96, 96, b, diags));
        CHECK(diags.empty());

        auto zeroDoc = SolidDoc("", "var $bm_rt = 50 + wiggle(5, 0) - 100;", 96, 96);
        auto plainDoc = SolidDoc("", "var $bm_rt = 50;", 96, 96);
        REQUIRE(Render(zeroDoc, 70, 96, 96, zero, diags));
        CHECK(diags.empty());
        REQUIRE(Render(plainDoc, 70, 96, 96, plain, diags));
        CHECK(zero.px == plain.px);

        // key() 是 AE 的 1-based 索引；越界必须抛出可由 try/catch 捕获的异常
        auto caughtDoc = SolidDoc("var $bm_rt=[10,8]; try { key(numKeys + 1); } catch(e) { $bm_rt=[30,8]; }");
        Raster shot;
        REQUIRE(Render(caughtDoc, 0, 96, 96, shot, diags));
        CHECK(diags.empty());
        CHECK(FirstOpaqueX(shot) == 30);

        auto validDoc = SolidDoc("var $bm_rt=[key(numKeys).index == 1 ? 30 : 10,8];");
        REQUIRE(Render(validDoc, 0, 96, 96, shot, diags));
        CHECK(diags.empty());
        CHECK(FirstOpaqueX(shot) == 30);
    }
    REQUIRE(Initializer::term() == Result::Success);
}

TEST_CASE("Lottie Expressions Path Roundtrip", "[tvgLottie]")
{
    REQUIRE(Initializer::init(0) == Result::Success);
    {
        Raster plain, roundtrip, direct, converted;
        vector<LottieAnimation::Diagnostic> diags;
        REQUIRE(Render(ShapeDoc(), 0, 96, 96, plain, diags));
        CHECK(diags.empty());
        CHECK(OpaqueCount(plain) > 0);

        REQUIRE(Render(ShapeDoc("var $bm_rt; var p=thisProperty.points(); var i=thisProperty.inTangents(); var o=thisProperty.outTangents(); $bm_rt = createPath(p,i,o,thisProperty.isClosed());"), 0, 96, 96, roundtrip, diags));
        CHECK(diags.empty());
        CHECK(roundtrip.px == plain.px);

        REQUIRE(Render(ShapeDoc("$bm_rt = thisProperty;"), 0, 96, 96, direct, diags));
        CHECK(diags.empty());
        CHECK(direct.px == plain.px);

        REQUIRE(Render(ShapeDoc("var $bm_rt = createPath([fromCompToSurface([8,8]), fromCompToSurface([48,8]), fromCompToSurface([48,28]), fromCompToSurface([8,28])],[],[],true);"), 0, 96, 96, converted, diags));
        CHECK(diags.empty());
        CHECK(converted.px == plain.px);
    }
    REQUIRE(Initializer::term() == Result::Success);
}

TEST_CASE("Lottie Expressions Static Color Fallback", "[tvgLottie]")
{
    REQUIRE(Initializer::init(0) == Result::Success);
    {
        const auto doc = ShapeDoc("", "var $bm_rt;\n$bm_rt = comp('final comp').layer('color control').effect('color 1')('ADBE Color Control-0001');");
        Raster shot;
        vector<LottieAnimation::Diagnostic> diags;
        bool used = true;
        REQUIRE(Render(doc, 0, 96, 96, shot, diags, false, &used));
        CHECK(HasIssue(diags, LottieAnimation::Issue::MissingMember));
        CHECK(!used);

        REQUIRE(Render(doc, 0, 96, 96, shot, diags, true, &used));
        CHECK(diags.empty());
        CHECK(used);
        CHECK(OpaqueCount(shot) > 0);
        CHECK(shot.px[15 * 96 + 20] == 0xff00ff00u);

        // 目标合成存在或表达式不是直接取色时不能启用兜底
        auto extraDoc = ShapeDoc("", "var $bm_rt;\n$bm_rt = comp('final comp').layer('color control').effect('color 1')('ADBE Color Control-0001');\n$bm_rt[0] = 0.5;");
        REQUIRE(Render(extraDoc, 0, 96, 96, shot, diags, true, &used));
        CHECK(HasIssue(diags, LottieAnimation::Issue::MissingMember));
        CHECK(!used);
    }
    REQUIRE(Initializer::term() == Result::Success);
}

#endif
#endif
