// SPDX-License-Identifier: MPL-2.0

#include "graphics/display.hpp"
#include "graphics/surface_store.hpp"
#include "fd_program_target.hpp"
#include "vulkan_gles_renderer.hpp"
#include "program_target_fence.hpp"
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <fcntl.h>
#include <iostream>
#include <utility>

using namespace ilemu;

// Inject one queue rejection without changing the renderer or Vulkan driver.
static bool reject_next_submit;
extern "C" VKAPI_ATTR VkResult VKAPI_CALL __real_vkQueueSubmit(
    VkQueue, std::uint32_t, const VkSubmitInfo*, VkFence);
extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkQueueSubmit(
    VkQueue queue, std::uint32_t count, const VkSubmitInfo* submits, VkFence fence)
{
    if (std::exchange(reject_next_submit, false))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    return __real_vkQueueSubmit(queue, count, submits, fence);
}

static void check_fences()
{
    int descriptors[2];
    assert(pipe(descriptors) == 0);
    {
        // A missing entry point leaves ownership with the caller.
        ProgramTargetFence unresolved { descriptors[0] };
        assert(unresolved.get() == descriptors[0]);
    }
    assert(fcntl(descriptors[0], F_GETFD) == -1);
    for (bool success : { false, true }) {
        // EGL can consume the descriptor and recycle its number even
        // before a failed import returns to the caller.
        const auto create_sync = [success](int fd) {
            assert(close(fd) == 0);
            const int other = open("/dev/null", O_RDONLY);
            assert(other >= 0);
            if (other != fd) {
                assert(dup2(other, fd) == fd);
                assert(close(other) == 0);
            }
            return success;
        };
        {
            ProgramTargetFence imported { descriptors[1] };
            assert(create_sync(imported.take()) == success);
        }
        assert(fcntl(descriptors[1], F_GETFD) >= 0);
    }
    ProgramTargetFence ready { -1 };
    ready.publish(-1, [](int) { return -1; });
    assert(ready.take() == -1);
    try {
        ready.publish(descriptors[1], [](int input) -> int {
            assert(close(input) == 0);
            throw std::runtime_error { "return fence and wait failed" };
        });
        assert(false);
    } catch (const std::runtime_error&) { }
    for (int attempt = 0; attempt < 2; ++attempt) {
        try {
            static_cast<void>(ready.take());
            assert(false);
        } catch (const std::runtime_error&) { }
    }
    assert(pipe(descriptors) == 0);
    try {
        ready.publish(descriptors[0], [](int) { assert(false); return -1; });
        assert(false);
    } catch (const std::runtime_error&) { }
    assert(fcntl(descriptors[0], F_GETFD) == -1);
    assert(close(descriptors[1]) == 0);
}

int main()
{
    check_fences();
    using Status = GlesRenderer::FlushStatus;
    std::shared_ptr<GlesRenderer> renderer = create_vulkan_gles_renderer(
        {}, nullptr, GlesDeviceSelection::PreferHardware);
    if (!renderer)
        return 77; // Vulkan may be built on machines without an installed ICD.

    auto encoder = renderer->create_command_encoder();
    const HostSurfaceDescriptor descriptor { 2, 2, 8, surface_pixel_format_bgra };
    const HostRectangle full { 0, 0, 2, 2 };
    const auto a = renderer->create_surface({ 1, 1 }, descriptor);
    const auto b = renderer->create_surface({ 1, 2 }, descriptor);
    const auto image = [&](const auto& surface) {
        return renderer->native_image(*surface);
    };
    auto& counters = performance_counters();
    counters.reset(true);
    constexpr auto color = 0xff332211U;
    assert(encoder->fill(a, full, color));
    const auto write = image(a);
    assert(write.incarnation && write.revision > write.submitted);
    assert(renderer->try_flush_status() == Status::Unknown);
    // Reading A from the same stream must not force a submission or readback.
    assert(encoder->copy(a, b, full, full));
    assert(image(a).revision == write.revision);
    assert(counters.snapshot().submits == 0);
    assert(encoder->submit(PerfSubmitReason::Compositor));
    assert(renderer->try_flush_status() == Status::Covered);
    assert(image(a).submitted == write.revision);
    assert(image(b).submitted == image(b).revision);
    assert(renderer->flush(a->key()) && renderer->flush(b->key()));
    assert(counters.snapshot().submits == 1);
    assert(renderer->finish(b->key()));
    assert(image(a).completed == write.revision);
    assert(image(b).completed == image(b).revision);
    assert(counters.snapshot().readback_bytes == 0);

    // A flush on a different or unallocated FBO still drains earlier work.
    assert(encoder->fill(a, full, 0xffabcdefU));
    assert(image(a).revision > write.revision);
    assert(renderer->flush({ 1, 3 }));
    assert(image(a).submitted == image(a).revision);
    assert(renderer->try_flush_status() == Status::Clean);
    assert(renderer->finish({ 1, 3 }));
    assert(image(a).completed == image(a).revision);
    DisplayFrame frame;
    assert(renderer->read_surface(*b, frame));
    assert(frame.pixels == std::vector<std::uint32_t>(4, color));
    assert(b->cpu_generation() == b->gpu_generation());

    // Invalidating an unrelated image must not break the batch. An access
    // to the invalidated image itself still needs a lifetime boundary.
    assert(encoder->fill(a, full, color));
    const auto before = counters.snapshot().submits;
    renderer->invalidate(b->key());
    assert(counters.snapshot().submits == before);
    assert(renderer->finish(a->key()));
    assert(encoder->copy(a, b, full, full));
    renderer->invalidate(b->key());
    assert(counters.snapshot().submits == before + 2);

    // Retiring and reusing a key must not credit an old fence to its new image.
    assert(encoder->fill(a, full, color));
    assert(renderer->release(std::array { a->key() }));
    auto replacement = renderer->create_surface(a->key(), descriptor);
    assert(encoder->fill(replacement, full, color));
    const auto fresh = image(replacement);
    assert(fresh.incarnation != write.incarnation);
    assert(!fresh.submitted && !fresh.completed);
    assert(renderer->read_surface(*replacement, frame));
    assert(frame.pixels == std::vector<std::uint32_t>(4, color));
    assert(image(replacement).completed == fresh.revision);
    const auto stats = counters.snapshot();
    assert(stats.gles_sync[static_cast<unsigned>(PerfGlesSync::Flush)] == 1);
    assert(stats.gles_sync[static_cast<unsigned>(PerfGlesSync::Finish)] == 1);
    assert(stats.gles_sync[static_cast<unsigned>(PerfGlesSync::CleanElided)] == 2);
    assert(stats.submit_reasons[static_cast<unsigned>(PerfSubmitReason::GlesSync)] == 2);
    assert(stats.submit_reasons[static_cast<unsigned>(PerfSubmitReason::CpuReadback)] == 2);

    const auto reject_source_upload = [&](const auto& surface, auto reject) {
        const auto destination = renderer->create_surface({ 3, 2 }, descriptor);
        const auto prior = surface->gpu_generation();
        constexpr std::array pixels { 0xff112233U, 0xff445566U, 0xff778899U, 0xffaabbccU };
        surface->replace_cpu(pixels);
        const auto cpu = surface->cpu_generation();
        assert(prior < cpu);
        assert(encoder->copy(surface, destination, full, full));
        assert(surface->gpu_generation() == prior);
        reject();
        assert(surface->gpu_generation() == prior && surface->cpu_generation() == cpu);
        assert(surface->cpu_damage() == full);
        assert(renderer->release(std::array { destination->key() }));
        // A GPU consumer must upload the new pixels again. Reading the
        // source's CPU shadow directly would hide stale Vulkan residency.
        const auto retry = renderer->create_surface({ 3, 3 }, descriptor);
        assert(encoder->copy(surface, retry, full, full));
        assert(renderer->finish(retry->key()));
        assert(surface->gpu_generation() == cpu);
        assert(renderer->read_surface(*retry, frame));
        assert(std::ranges::equal(frame.pixels, pixels));
        assert(renderer->release(std::array { retry->key() }));
    };
    reject_source_upload(replacement, [&] {
        reject_next_submit = true;
        assert(!renderer->flush(replacement->key()) && !reject_next_submit);
    });

    // A partial CPU region update after a GPU-only fill must not lose the
    // surrounding GPU pixels if the first copy submission is rejected.
    {
        const auto partial = renderer->create_surface({ 3, 4 }, descriptor);
        assert(encoder->fill(partial, full, 0xff224466U));
        assert(renderer->finish(partial->key()));
        const auto prior = partial->gpu_generation();
        constexpr HostRectangle corner { 0, 0, 1, 1 };
        constexpr std::array patch { 0xff998877U };
        partial->replace_cpu_region(corner, patch);
        const auto cpu = partial->cpu_generation();
        assert(prior < cpu);
        const auto dropped = renderer->create_surface({ 3, 5 }, descriptor);
        assert(encoder->copy(partial, dropped, full, full));
        reject_next_submit = true;
        assert(!renderer->flush(dropped->key()) && !reject_next_submit);
        assert(renderer->release(std::array { dropped->key() }));

        const auto retry = renderer->create_surface({ 3, 6 }, descriptor);
        assert(encoder->copy(partial, retry, full, full));
        assert(renderer->finish(retry->key()));
        assert(renderer->read_surface(*retry, frame));
        constexpr std::array expected { 0xff998877U, 0xff224466U, 0xff224466U, 0xff224466U };
        assert(std::ranges::equal(frame.pixels, expected));
        assert(renderer->release(std::array { retry->key(), partial->key() }));
    }

    // External semaphore FDs are optional on Linux software drivers. Exercise
    // the real capture and publication paths wherever they are available.
    if (renderer->program_target_api() == GlesProgramTarget::Api::ExternalMemoryFd) {
        const auto surface = renderer->create_surface({ 3, 1 }, descriptor);
        assert(encoder->fill(surface, full, color));
        assert(renderer->finish(surface->key()));
        auto imported = std::static_pointer_cast<FdProgramTarget>(
            renderer->capture_program_target(surface, false));
        assert(imported && renderer->finish(surface->key()));
        const auto prior = image(surface);
        assert(prior.generation > surface->cpu_generation());
        const auto reject_publication = [&] {
            // The wrapper rejects the submit before the queue can wait
            // on the unsignalled external semaphore.
            assert(close(imported->begin_publication()) == 0);
            reject_next_submit = true;
            try {
                static_cast<void>(imported->publish());
                assert(false);
            } catch (const std::runtime_error&) { }
            assert(!reject_next_submit);
        };
        reject_publication();
        imported.reset();
        const auto restored = image(surface);
        assert(restored.incarnation == prior.incarnation && restored.image == prior.image);
        assert(restored.layout == prior.layout && restored.revision == prior.revision);
        assert(restored.submitted == prior.submitted && restored.completed == prior.completed);
        assert(surface->gpu_generation() == prior.generation);
        assert(surface->cpu_generation() < prior.generation);
        assert(renderer->try_flush_status() == Status::Clean);
        imported = std::static_pointer_cast<FdProgramTarget>(
            renderer->capture_program_target(surface, false));
        assert(imported);
        assert(renderer->read_surface(*surface, frame));
        assert(frame.pixels == std::vector<std::uint32_t>(4, color));
        std::clog << "Recovered GPU-only pixels after rejected external publication\n";

        reject_source_upload(surface, reject_publication);
        std::clog << "Retried CPU upload after rejected external publication\n";
        imported = std::static_pointer_cast<FdProgramTarget>(
            renderer->capture_program_target(surface, false));
        assert(imported);

        // A normal draw already advertised in the same rejected batch
        // must still be quarantined, even with a publication at the end.
        assert(encoder->fill(surface, full, 0xffabcdefU));
        reject_publication();
        assert(!image(surface).incarnation);
        assert(!renderer->read_surface(*surface, frame));
        assert(renderer->release(std::array { surface->key() }));
    }

    // Reject a batch writing both an established and a new backing. A
    // read-only input must survive, and neither old nor zero pixels may be
    // committed as the failed GPU generation.
    const auto source = renderer->create_surface({ 2, 1 }, descriptor);
    const auto fresh_target = renderer->create_surface({ 2, 2 }, descriptor);
    assert(encoder->fill(source, full, 0xffabcdefU));
    assert(renderer->finish(source->key()));
    const auto source_image = image(source);
    const auto baseline = replacement->cpu_generation();
    assert(encoder->copy(source, replacement, full, full));
    assert(encoder->fill(fresh_target, full, color));
    const auto rejected = image(replacement).revision;
    reject_next_submit = true;
    assert(!renderer->flush(replacement->key()) && !reject_next_submit);
    assert(!encoder->try_finish());
    assert(renderer->try_flush_status() == Status::Unknown);
    for (const auto& failed : { replacement, fresh_target }) {
        assert(!image(failed).incarnation);
        assert(!renderer->flush(failed->key()));
        assert(!renderer->finish(failed->key()));
        assert(!renderer->read_surface(*failed, frame));
        assert(!renderer->synchronize(frame, failed->key()));
        assert(!encoder->copy(failed, source, full, full));
        assert(failed->cpu_generation() < failed->gpu_generation());
    }
    assert(replacement->cpu_generation() == baseline);
    assert(image(source).revision == source_image.revision);
    assert(renderer->read_surface(*source, frame));
    assert(frame.pixels == std::vector<std::uint32_t>(4, 0xffabcdefU));
    assert(renderer->try_flush_status() == Status::Unknown);
    replacement->replace_cpu(std::array { color, color, color, color });
    assert(encoder->fill(replacement, { 0, 0, 1, 1 }, 0xffabcdefU));
    assert(renderer->finish(replacement->key()));
    assert(image(replacement).revision > rejected);
    assert(renderer->read_surface(*replacement, frame));
    assert((frame.pixels == std::vector<std::uint32_t> { 0xffabcdefU, color, color, color }));
    assert(renderer->try_flush_status() == Status::Unknown);
    assert(renderer->release(std::array { fresh_target->key() }));
    assert(renderer->try_flush_status() == Status::Clean);
    assert(!renderer->read_surface(*fresh_target, frame));

    // Readback itself can be the first submission boundary. A later
    // invalidation must not make its stale HostSurface shadow readable.
    assert(encoder->fill(source, full, color));
    reject_next_submit = true;
    assert(!renderer->read_surface(*source, frame) && !reject_next_submit);
    assert(renderer->try_flush_status() == Status::Unknown);
    assert(!renderer->read_surface(*source, frame));
    renderer->invalidate(source->key());
    assert(!renderer->read_surface(*source, frame));
    source->replace_cpu(std::array { color, color, color, color });
    assert(renderer->read_surface(*source, frame));
    assert(frame.pixels == std::vector<std::uint32_t>(4, color));
}
