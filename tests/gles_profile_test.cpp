// SPDX-License-Identifier: MPL-2.0

#include "gles_shader_scan.hpp"
#include "foundation/performance.hpp"

#include <array>
#include <cassert>
#include <thread>

using namespace ilemu;
using Profile = GlesProgramInterfaceProfile;
using Operation = GlesFilterProfile::Operation;

static void interfaces()
{
    using shader::strip_comments;
    assert(strip_comments("a// /* ignored\nb/* // \n*/c") == "a\nbc");
    assert(strip_comments("x/* open // tail\ny") == "x/* open \ny");
    assert(strip_comments("x/**/y/*a/*b*/z") == "xyz");
    assert(strip_comments("\"a//b\"\nc") == "\"a\nc");
    assert(strip_comments(std::string(100000, '/') + "\nend") == "\nend");
    const auto profile = Profile::from_sources(R"(
        attribute highp vec4 vertex_position;
        attribute/*boundary*/mediump
            vec2 coords;
        void main(){gl_Position = vertex_position;}
    )",
        R"(
        // /* uniform sampler2D ignored;
        uniform lowp sampler2D
            image[4];
        void main(){gl_FragColor = texture2D(image[0],coords);}
        /* uniform sampler2D ignored;
    )");
    assert(profile.matrix_texture_inputs[0].attribute == "coords");
    assert(profile.matrix_texture_inputs[0].sampler == "image");
    const auto transparent = [](std::string_view source) {
        return Profile::from_sources({ }, source).transparent_output;
    };
    assert(transparent(
        "void main(void){lowp vec4 z=vec4(0.00);gl_FragData [ 0 ]=color*z;}"));
    assert(!transparent("void ma/**/in(){vec4 z=vec4(0);gl_FragColor=az;}"));
    assert(transparent("void main(){vec4 z=vec4(0);gl_FragColor=z;}"));
    assert(transparent("void main(){vec4 z=vec4(0);gl_FragColor=z*color;}"));
    assert(!transparent(
        "void main(){vec4 z=vec4(0);gl_FragColor=color*z;discard;}"));
    for (bool inverse : { false, true }) {
        std::string helper =
            "lowp vec4 blend(highp vec4 x,vec4 y){mediump float u=";
        if (inverse)
            helper += "1.00 - ";
        helper += R"(dot(y.rgb,vec3(.2125,0.7154,.0721));
            x=x*(u*u)*(u*u);return y*(1.-x.a)+x;}
            void main(){vec4 s=color;vec4 t=gl_LastFragData[0];vec4 d=t;gl_FragColor=blend(s,d);})";
        auto result = Profile::from_sources({ }, helper);
        assert(result.framebuffer_fetch);
        assert(result.fragment_operation ==
               (inverse ? GlesFragmentOperation::InverseLuminanceSourceOver
                        : GlesFragmentOperation::LuminanceSourceOver));
        helper[helper.find("y.rgb")] = 'x';
        assert(!Profile::from_sources({ }, helper).framebuffer_fetch);
    }
}

static void filters()
{
    const std::string sample = "mediump vec4 s = texture2D(tex, a);";
    const auto classify = [&](const std::string& expression) {
        return Profile::from_sources({ }, sample + expression).filter;
    };
    assert(
        classify("gl_FragColor=s/s.a;").operation == Operation::Unpremultiply);
    assert(classify("gl_FragColor=s/t.a;").operation == Operation::None);
    assert(classify("float l=dot(s.rgb,vec3(.2125,.7154,.0721));return "
                    "vec4(s.rgb,l*l);")
               .operation == Operation::LuminanceAlpha);
    assert(classify("gl_FragData[0]=vec4(color0.rgb+s.rgb*(1.0-color0.a),"
                    "color0.a+s.a*(1.0-color0.a));")
               .operation == Operation::PremultipliedColorOverSample);
    const auto matrix =
        classify("gl_FragColor=vec4(s.r*M[0]+s.g*M[1]+s.b*M[2]+s.a*M[3],s.a);");
    assert(matrix.operation == Operation::ColorMatrix &&
           matrix.color_matrix == "M");
    const std::string vertex =
        "vec2 base=uv*T.xy+T.zw; a=base+O[1]*T.xy;b=base-O[2]*T.xy;";
    const auto fragment = sample + R"(highp vec4 z=texture2D(tex,b);
        vec4 acc=s*w[2].y;acc=z*w.z+acc;gl_FragColor=acc;)";
    const auto weighted = GlesFilterProfile::from_sources(vertex, fragment);
    assert(weighted.operation == Operation::WeightedSamples);
    assert(weighted.coordinate_attribute == "uv" &&
           weighted.coordinate_transform == "T");
    assert(weighted.sampler == "tex" && weighted.offsets == "O" &&
           weighted.weights == "w");
    assert(weighted.taps.size() == 2 && weighted.taps[0].weight_index == 9 &&
           weighted.taps[1].weight_index == 2);
    assert(weighted.taps[1].offset_sign == -1 &&
           weighted.taps[1].offset_index == 2);
    assert(Profile::from_sources(vertex, fragment).filter.operation ==
           weighted.operation);
    assert(Profile::from_sources(vertex + "unused=base+O[1024]*T.xy;", fragment)
               .filter.operation == Operation::None);
    assert(classify("z=texture2D(other,b);gl_FragColor=s/s.a;").operation ==
           Operation::None);
}

static void cache()
{
    using shader::cached_profile;
    const auto first = cached_profile("a", "bc");
    const auto second = cached_profile("ab", "c");
    assert(first != second);
    for (size_t i = 2; i < shader::cache_capacity; ++i)
        cached_profile(std::to_string(i), "");
    assert(first == cached_profile("a", "bc"));
    cached_profile("new", "");
    assert(second != cached_profile("ab", "c"));
    assert(first == cached_profile("a", "bc"));
    const std::string large(shader::max_source_bytes, ' ');
    assert(cached_profile(large, "x") != cached_profile(large, "x"));
    auto copy = Profile::from_sources("a", "bc");
    copy.position_attribute.clear();
    assert(!first->position_attribute.empty());
    std::array<decltype(cached_profile({ }, { })), 8> results;
    std::array<std::thread, 8> threads;
    for (size_t i = 0; i < threads.size(); ++i)
        threads[i] = std::thread(
            [&, i] { results[i] = cached_profile("parallel", "link"); });
    for (auto& t : threads)
        t.join();
    for (const auto& result : results)
        assert(result == results.front());
}

static void sync_reasons()
{
    auto& counters = performance_counters();
    counters.reset(true);
    counters.record_gles_sync(PerfGlesSync::CleanElided);
    assert(counters.begin_display_window());
    for (const auto reason : { PerfGlesSync::Flush, PerfGlesSync::Finish,
             PerfGlesSync::TargetExport, PerfGlesSync::TargetImport }) {
        counters.record_submit(PerfSubmitReason::GlesSync);
        counters.record_gles_sync(reason);
    }
    counters.record_submit(PerfSubmitReason::CpuReadback);
    counters.record_submit(PerfSubmitReason::TextureHazard);
    counters.record_gles_sync(PerfGlesSync::CoveredElided);
    counters.record_gles_sync(PerfGlesSync::TargetReused);
    counters.record_gles_sync(PerfGlesSync::DeferredClear);
    counters.record_gles_sync(PerfGlesSync::ClearElidedExport);
    counters.record_gles_sync(PerfGlesSync::ResidentSample);
    counters.record_gles_sync(PerfGlesSync::ResidentPublishEvict);
    const auto window = counters.end_display_window();
    assert(window && window->submits == 6);
    assert(window->submit_reasons[static_cast<size_t>(PerfSubmitReason::GlesSync)] == 4);
    constexpr std::string_view labels =
        "gles-sync[flush/finish/target-export/target-import/"
        "clean-elided/covered-elided/target-reused/deferred-clear/"
        "clear-elided-export/resident-sample/resident-publish-evict]:";
    assert(format_display_performance_summary(*window, "test").find(
               std::string { labels } + "1/1/1/1/0/1/1/1/1/1/1") != std::string::npos);
    assert(format_performance_summary(counters.snapshot()).find(
               std::string { labels } + "1/1/1/1/1/1/1/1/1/1/1") != std::string::npos);
    counters.reset(false);
    counters.record_gles_sync(PerfGlesSync::Flush);
    for (auto count : counters.snapshot().gles_sync)
        assert(count == 0);
}

int main()
{
    interfaces();
    filters();
    cache();
    sync_reasons();
}
