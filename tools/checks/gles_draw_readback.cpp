// SPDX-License-Identifier: MPL-2.0
#include "graphics/framebuffer_composition.hpp"
#include "graphics/gles_clip_position.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "graphics/surface_store.hpp"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <future>

namespace {
using namespace ilemu;
using namespace std::chrono_literals;

void require(bool value, std::string_view failure)
{
    if (!value) {
        std::cerr << failure << '\n';
        std::exit(EXIT_FAILURE);
    }
}

void check_framebuffer_background()
{
    constexpr DisplayGeometry geometry { 2, 2 };
    constexpr FramebufferRectangle full { 0, 0, 2, 2 };
    const std::vector<std::uint32_t> image {
        0x00000000, 0x80302010, 0xff246810, 0x22010203
    };
    for (const auto background : { 0U, 0xff000000U, 0xff123456U }) {
        for (const auto destination : { full, FramebufferRectangle { 1, 0, 1, 2 },
                 FramebufferRectangle { 3, 0, 2, 2 } }) {
            auto source = image;
            auto reference_source = image;
            std::vector<std::uint32_t> actual;
            std::vector<std::uint32_t> expected(geometry.pixel_count(), background);
            blend_framebuffer_layer(expected, geometry, reference_source, geometry,
                full, destination);
            blend_framebuffer_layer(actual, geometry, source, geometry, full,
                destination, background);
            require(actual == expected, "first plane differs from source-over on the solid background");

            source = reference_source = image;
            blend_framebuffer_layer(expected, geometry, reference_source, geometry, full, full);
            blend_framebuffer_layer(actual, geometry, source, geometry, full, full, background);
            require(actual == expected, "second plane lost the pixels of the first plane");
        }
    }
}

void await(const std::shared_ptr<GlesWorkResult>& result)
{
    require(result != nullptr, "worker refused command");
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (!result->ready()) {
        const auto generation = gles_completion_generation();
        if (!result->ready())
            wait_gles_host_activity(generation, 2ms);
        require(std::chrono::steady_clock::now() < until, "worker completion timed out");
    }
    require(result->succeeded(), "worker command failed");
}

class Renderer final : public GlesProgramRenderer {
public:
    std::optional<Limits> limits() override { return Limits {}; }
    LinkResult link(std::uint32_t, std::string_view, std::string_view,
        const std::map<std::string, std::uint32_t, std::less<>>&) override
    {
        return { .linked = true };
    }
    bool erase(std::uint32_t) override { return true; }
    bool contains(std::uint32_t) const override { return true; }
    std::optional<std::array<std::int32_t, 3>> precision(
        std::uint32_t, std::uint32_t) override { return {}; }
    bool draw(const DisplayFrame& frame, GlesRenderTargetKey,
        const GlesProgramDraw&, std::uint32_t, const GlesRasterState&) override
    {
        frame_ = frame;
        return true;
    }
    bool readback(DisplayFrame& frame, GlesRenderTargetKey) override
    {
        frame = frame_;
        return true;
    }
    bool readback_scissored(DisplayFrame& frame, GlesRenderTargetKey,
        const std::array<std::int32_t, 4>& scissor,
        std::optional<HostRectangle>& region) override
    {
        if (frame_.width != 2 || frame_.height != 1 ||
            scissor != std::array<std::int32_t, 4>{1, 0, 1, 1})
            return false;
        region = HostRectangle {1, 0, 1, 1};
        frame = DisplayFrame {1, 1, 0, {frame_.pixels[1]}};
        return true;
    }
    std::string_view name() const override { return "retained target fixture"; }
private:
    DisplayFrame frame_;
};

void check_clip_position()
{
    constexpr std::string_view source =
        "#version 100\r\nattribute highp vec4 vertex_position;"
        "uniform highp mat4 vertex_matrix; varying highp vec2 xy;"
        "void main(){gl_Position=vertex_matrix*vertex_position;xy=gl_Position.xy;}";
    const auto clip = gles_clip_position_attribute(source);
    require(clip && clip->matrix_position && clip->name == "vertex_position",
        "stock matrix shader has no certified clip position");
    for (const auto shader : {
            "attribute vec4 p;void main(){gl_Position=p;// hidden\rgl_Position=-p;\n}",
            "attribute vec4 p;void main(){gl_Position=p;gl_Position.y+=1.0;}",
            "attribute vec4 p;void main(){if(true)return;gl_Position=p;}",
            "attribute vec4 p;void main(){vec4 p=vec4(0.0);gl_Position=p;}",
            "#define p q\nattribute vec4 p;void main(){gl_Position=p;}" }) {
        require(!gles_clip_position_attribute(shader), "unsafe shader certified for partial readback");
    }
}

void check()
{
    check_clip_position();
    configure_gles_program_renderer_factory([](std::string*) -> std::unique_ptr<GlesProgramRenderer> {
        return std::make_unique<Renderer>();
    });
    std::shared_ptr<GlesValueResult<GlesProgramWorker::Initialization>> init;
    auto worker = GlesProgramWorker::begin_create(init);
    require(worker && init, "worker initialization was refused");
    await(init->completion);
    worker->complete_initialization(std::move(init->value));
    init.reset();
    GlesProgramState::Program program;
    GlesProgramDraw draw { .state = &program };
    SurfaceStore surfaces;
    const auto submit = [&](std::uint32_t pixel, std::size_t issuer) {
        std::size_t bytes {};
        const auto prepared = worker->prepare_draw(DisplayFrame { 1, 1, 0, {pixel} },
            {}, draw, 0, {}, issuer, bytes, false, false, surfaces);
        require(prepared != nullptr, "could not reserve draw");
        return worker->enqueue_draw(prepared, GlesProgramWorker::DrawOutput::CpuFrame);
    };

    auto first = submit(0x11223344, 1);
    auto second = submit(0xffaabbcc, 2);
    await(first);
    await(second);
    require(first->frame.pixels == std::vector<std::uint32_t> {0x11223344} &&
        second->frame.pixels == std::vector<std::uint32_t> {0xffaabbcc},
        "overlapping draws returned the wrong target contents");
    first.reset();
    second.reset();

    {
        DisplayFrame input {2, 1, 0, {0x11, 0x22}};
        GlesRasterState raster;
        raster.scissor_enabled = true;
        raster.scissor_box = {1, 0, 1, 1};
        std::size_t bytes {};
        const auto ordinary = worker->prepare_draw(input, {}, draw, 0, raster,
            1, bytes, false, false, surfaces);
        require(ordinary != nullptr, "could not prepare ordinary scissored draw");
        const auto full = worker->enqueue_draw(ordinary, GlesProgramWorker::DrawOutput::CpuFrame);
        await(full);
        require(full->frame.pixels == input.pixels &&
            !GlesProgramWorker::cpu_draw_readback_region(*ordinary),
            "ordinary draw lost pixels outside its scissor");

        const auto* allocation = input.pixels.data();
        const auto owned = worker->prepare_cpu_draw(input, {}, draw, 0, raster, 2, surfaces);
        require(owned && GlesProgramWorker::cpu_draw_baseline(*owned).data() == allocation,
            "worker did not take ownership of the CPU input");
        const auto compact = worker->enqueue_draw(owned, GlesProgramWorker::DrawOutput::CpuFrame);
        await(compact);
        const auto region = GlesProgramWorker::cpu_draw_readback_region(*owned);
        const auto baseline = GlesProgramWorker::take_cpu_draw_baseline(*owned);
        require(region && region->x == 1 && region->y == 0 &&
            region->width == 1 && region->height == 1 &&
            compact->frame.width == 1 && compact->frame.height == 1 &&
            compact->frame.pixels == std::vector<std::uint32_t> {0x22} &&
            baseline.data() == allocation && baseline == std::vector<std::uint32_t> {0x11, 0x22},
            "owned draw lost its compact output or original CPU baseline");
    }

    {
        HostSurface surface({}, { .width = 2, .height = 1 });
        std::vector<std::uint32_t> pixels { 0x11, 0x22 };
        const auto* allocation = pixels.data();
        auto baseline = surface.replace_cpu_retained(std::move(pixels));
        require(baseline && baseline->pixels.data() == allocation,
            "publishing an immutable CPU image copied its allocation");
        const std::weak_ptr<const DisplayFrame> previous = baseline;
        {
            const auto mapping = surface.map_cpu(false);
            require(mapping.frame().pixels.data() == allocation,
                "const mapping did not use the current retained pixels");
        }
        auto invalid = surface.replace_cpu_retained({0x99});
        require(!invalid && surface.snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels == baseline->pixels,
            "an invalid new frame displaced the current pixels");

        GlesRasterState raster;
        raster.scissor_enabled = true;
        raster.scissor_box = {1, 0, 1, 1};
        auto prepared = worker->prepare_cpu_draw(baseline, {}, draw, 0, raster, 1, surfaces, 7);
        require(prepared && GlesProgramWorker::cpu_draw_baseline(*prepared).data() == allocation,
            "worker did not share the retained baseline allocation");
        baseline.reset();
        std::promise<void> start_draw;
        auto permit = start_draw.get_future().share();
        const auto blocker = enqueue_gles_host_work(0, [permit](DisplayFrame&) {
            permit.wait();
            return true;
        });
        require(blocker != nullptr, "worker did not admit the blocking command");
        auto compact = worker->enqueue_draw(prepared, GlesProgramWorker::DrawOutput::CpuFrame);
        {
            auto mapping = surface.map_cpu(true);
            mapping.frame().pixels[1] = 0x33;
        }
        start_draw.set_value();
        await(compact);
        require(!previous.expired() && compact->frame.pixels == std::vector<std::uint32_t> {0x22},
            "a later surface write changed a retained frame in flight");
        auto writable = GlesProgramWorker::take_cpu_draw_baseline(*prepared);
        writable[0] = 0xff;
        require(GlesProgramWorker::cpu_draw_baseline(*prepared)[0] == 0x11 &&
                surface.snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels ==
                    std::vector<std::uint32_t> {0x11, 0x33},
            "a retained frame was mutable or lost the later surface write");
        compact.reset();
        prepared.reset();
        await(enqueue_gles_host_work(0, [](DisplayFrame&) { return true; }));
        require(previous.expired(), "the superseded image survived its completed draw");
    }

    {
        constexpr std::uint32_t extent = 3000;
        HostSurface surface({}, { .width = extent, .height = extent });
        auto frame = surface.replace_cpu_retained(
            std::vector<std::uint32_t>(std::size_t {extent} * extent));
        auto reserved = worker->prepare_cpu_draw(frame, {}, draw, 0, {}, 1, surfaces);
        auto refused = worker->prepare_cpu_draw(frame, {}, draw, 0, {}, 2, surfaces);
        require(reserved && !refused, "the retained CPU input bypassed its 64 MiB preparation credit");
        reserved.reset();
        auto admitted = worker->prepare_cpu_draw(frame, {}, draw, 0, {}, 2, surfaces);
        require(admitted != nullptr, "retiring the retained input did not return its credit");
    }

    {
        HostSurface surface({}, { .width = 4, .height = 2 });
        auto initial_frame = surface.replace_cpu_retained({1, 2, 3, 4, 5, 6, 7, 8});
        const auto* storage = initial_frame->pixels.data();
        const std::weak_ptr<const DisplayFrame> retired = initial_frame;
        const auto accept = [] { return true; };
        const std::array compact { 102U, 103U, 106U, 107U };
        auto next = surface.replace_cpu_retained_region({1, 0, 2, 2}, compact, std::move(initial_frame), accept);
        require(next && next->pixels.data() == storage && retired.expired(),
            "a detached compact draw copied storage or kept its old weak publication alive");
        require(next->pixels == std::vector<std::uint32_t> {1, 102, 103, 4, 5, 106, 107, 8},
            "compact host pixels were placed in the wrong rows");
        const auto active_reader = next;
        const std::array next_compact { 215U, 216U };
        const auto generation = surface.cpu_generation();
        const auto rejected = surface.replace_cpu_retained_region(
            {2, 1, 2, 1}, next_compact, next, [] { return false; });
        require(!rejected && surface.cpu_generation() == generation &&
                surface.snapshot_cpu(PerfCpuMapReason::Internal).frame.pixels == active_reader->pixels,
            "a rejected guest write updated the host snapshot or damage");
        auto latest = surface.replace_cpu_retained_region(
            {2, 1, 2, 1}, next_compact, std::move(next), accept);
        require(latest && latest->pixels.data() != storage && active_reader->pixels[6] == 107 &&
                    latest->pixels == std::vector<std::uint32_t> {1, 102, 103, 4, 5, 106, 215, 216},
            "a retained reader observed a later partial write");
        surface.replace_cpu(std::vector<std::uint32_t>(8, 0));
        const auto displaced = surface.replace_cpu_retained_region(
            {2, 1, 2, 1}, next_compact, std::move(latest), accept);
        require(displaced && displaced->pixels[0] == 1 && displaced->pixels[7] == 216,
            "a displaced baseline did not reconstruct its original frame");
    }

    // Program linking reserves the full result budget. A completed draw's
    // issuer still exists, but its observed pixels must release their credit.
    const auto link = worker->enqueue_link(3, "", "", {});
    require(link != nullptr, "completed draw kept the program link budget");
    await(link->completion);
    require(link->value.result.linked, "new program did not link");
}
} // namespace

int main()
{
    check_framebuffer_background();
    check();
    ilemu::shutdown_gles_program_worker();
    std::cout << "GLES ordered readback and subsequent program link passed\n";
}
