// SPDX-License-Identifier: MPL-2.0
#include "arm64_metal_internal.hpp"
#include "foundation/performance.hpp"
#include <algorithm>
#include <cstring>

namespace ilemu {
using namespace metal_runtime;
namespace {
    constexpr Word max_transfer = 256ull << 20;
    struct Format {
        Word code;
        MetalFormat format;
        uint32_t size;
    };
    constexpr Format formats[] = { { 1, MetalFormat::A8Unorm, 1 },
        { 10, MetalFormat::R8Unorm, 1 }, { 30, MetalFormat::RG8Unorm, 2 },
        { 40, MetalFormat::B5G6R5Unorm, 2 },
        { 41, MetalFormat::A1BGR5Unorm, 2 }, { 42, MetalFormat::ABGR4Unorm, 2 },
        { 43, MetalFormat::BGR5A1Unorm, 2 }, { 70, MetalFormat::RGBA8Unorm, 4 },
        { 71, MetalFormat::RGBA8Unorm_sRGB, 4 },
        { 80, MetalFormat::BGRA8Unorm, 4 },
        { 81, MetalFormat::BGRA8Unorm_sRGB, 4 },
        { 115, MetalFormat::RGBA16Float, 8 },
        { 125, MetalFormat::RGBA32Float, 16 },
        { 252, MetalFormat::Depth32Float, 4 },
        { 253, MetalFormat::Stencil8, 1 },
        { 260, MetalFormat::Depth32Float_Stencil8, 8 } };
    Format format(Word code)
    {
        for (auto item : formats)
            if (item.code == code)
                return item;
        throw std::runtime_error(
            "Unsupported Metal pixel format " + std::to_string(code));
    }
    MetalAddress address(Word mode)
    {
        if (mode == 4)
            return MetalAddress::Zero;
        check(mode == 0 || mode == 2 || mode == 3,
            "Unsupported Metal sampler address mode");
        return mode == 0   ? MetalAddress::Clamp
               : mode == 2 ? MetalAddress::Repeat
                           : MetalAddress::Mirror;
    }
}
Object::~Object()
{
    if (allocation && contents)
        (void)allocation->unmap(contents, length);
    for (auto [_, variant] : variants)
        host->destroy_compute_pipeline(variant);
    if (!handle)
        return;
    switch (kind) {
    case Buffer:
        host->destroy_buffer(handle);
        break;
    case Texture:
        host->destroy_texture(handle);
        break;
    case RenderState:
        host->destroy_render_pipeline(handle);
        break;
    case ComputeState:
        host->destroy_compute_pipeline(handle);
        break;
    case Sampler:
        host->destroy_sampler(handle);
        break;
    case Depth:
        host->destroy_depth_stencil_state(handle);
        break;
    default:
        break;
    }
}
void Object::sync(AddressSpace64& memory, bool upload)
{
    // No guest executes in this task while we own the submission. Compare
    // each page so unchanged GPU input never dirties guest COW mappings.
    auto data = host->contents(handle);
    check(data.size() >= length);
    if (!upload)
        host->synchronize_buffer(handle, false);
    std::array<std::byte, AddressSpace64::page_size> page;
    bool dirty = false;
    for (Word offset = 0; offset < length; offset += page.size()) {
        auto guest =
            std::span(page).first(std::min<Word>(page.size(), length - offset));
        auto gpu = std::as_writable_bytes(data.subspan(offset, guest.size()));
        check(memory.copy_out(contents + offset, guest));
        if (std::memcmp(guest.data(), gpu.data(), guest.size()) == 0)
            continue;
        if (upload)
            std::memcpy(gpu.data(), guest.data(), guest.size());
        else
            check(memory.write(contents + offset, gpu));
        dirty = true;
    }
    if (upload && dirty)
        host->synchronize_buffer(handle, true);
}
std::shared_ptr<Arm64DisplayResources::NativeImage> Surface::prepare_scanout(
    const SurfaceStore&)
{
    auto* tracker = SurfaceStore::shared_page_tracker(pages);
    if (!tracker || !generation || generation != tracker->generation())
        image->current = false;
    return image->current ? image : nullptr;
}
bool Surface::settle_seed()
{
    // Metal publishes synchronously after the command buffer completes.
    // A subsequent writable IOSurface lock invalidates this fence until
    // the writer publishes its own seed.
    auto state = publication.lock();
    return state && state->published_seed.load() == state->seed.load();
}
void Surface::upload()
{
    auto* tracker = SurfaceStore::shared_page_tracker(pages);
    auto current = tracker ? tracker->generation() : std::nullopt;
    if (!current || current != generation) {
        image->current = false;
        auto pixels = SurfaceStore::read_shared_argb(pages);
        check(pixels.has_value());
        image->surface->replace_cpu(std::move(*pixels));
        generation = current;
    }
}
void Surface::publish(Arm64DisplayResources& display)
{
    image->current = false;
    DisplayFrame frame;
    check(image->renderer->read_surface(*image->surface, frame));
    auto& desc = pages.mapping.metadata;
    check(display.write_retained_surface_argb(pages, frame.pixel_span(),
        { 0, 0, desc.width, desc.height }, { },
        SurfaceStore::ArgbSource::FullSurface, &generation));
    if (auto state = display.deferred_surface(pages)) {
        publication = state;
        state->producer = shared_from_this();
        image->current = generation.has_value();
    }
}
std::vector<uint8_t> Arm64MetalBridge::Impl::bytes(Word address, Word size)
{
    check(address && size && size <= max_transfer &&
          memory.accessible(address, size, MemoryPermission::Read));
    std::vector<uint8_t> data(size);
    check(memory.copy_out(address, std::as_writable_bytes(std::span(data))));
    return data;
}
void Arm64MetalBridge::Impl::transfer(
    const Arm64State& state, Name name, Object& o)
{
    const bool upload = name.starts_with("replace");
    const bool slice = name.find("slice:") != Name::npos;
    const auto& x = state.x;
    if (slice)
        check(x[upload ? 4 : 7] == 0);
    auto region = indirect<MTLRegion>(memory, state,
        upload  ? 2
        : slice ? 5
                : 4);
    check(region.origin.z == 0 && region.size.depth == 1);
    MetalRegion r { narrow(region.origin.x), narrow(region.origin.y),
        narrow(region.size.width), narrow(region.size.height),
        narrow(x[upload  ? 3
                 : slice ? 6
                         : 5]) };
    auto ptr = x[upload ? (slice ? 5 : 4) : 2];
    Word row = narrow(x[upload ? (slice ? 6 : 5) : 3]);
    auto width = Word(r.width) * format(o.format).size;
    if (!row)
        row = width;
    check(
        row >= width && r.height && r.width && row <= max_transfer / r.height);
    auto data = bytes(ptr, row * (r.height - 1) + width);
    if (o.texture.linear)
        lookup(o.owner, Buffer)->sync(memory, true);
    if (o.surface)
        o.surface->upload();
    if (upload) {
        if (o.surface)
            o.surface->image->current = false;
        host->replace_region(o.handle, r, narrow(row), data);
        if (o.texture.linear)
            lookup(o.owner, Buffer)->sync(memory, false);
        if (o.surface)
            o.surface->publish(*display);
    } else {
        host->get_bytes(o.handle, r, narrow(row), data);
        check(memory.write(ptr, std::as_bytes(std::span(data))));
    }
}

Task Arm64MetalBridge::Impl::make(Frame& f, Name name, Obj receiver)
{
    const auto& x = f.original.x;
    Word desc = x[2];
    if (receiver->kind == Queue) {
        auto o = make_object(Commands);
        o->owner = x[0];
        o->submission = std::make_unique<Submission>();
        co_return co_await instance(f, o, false);
    }
    if (name.starts_with("newCommandQueue"))
        co_return co_await instance(f, make_object(Queue));
    if (name.starts_with("newBuffer")) {
        bool no_copy = name.starts_with("newBufferWithBytesNoCopy");
        bool empty = name.starts_with("newBufferWithLength:");
        auto o = make_object(Buffer);
        o->length = empty ? x[2] : x[3];
        check(o->length && o->length <= max_transfer);
        auto rw = MemoryPermission::Read | MemoryPermission::Write;
        if (no_copy) {
            // Read-only image mappings can back sampled textures. Actual
            // GPU writes still go through the protected guest copyout path.
            check(memory.accessible(desc, o->length, MemoryPermission::Read));
            o->contents = desc;
        } else {
            o->allocation = &memory;
            o->contents =
                memory
                    .allocate(o->length, rw, 0, AddressSpace64::user_page_size)
                    .value_or(0);
            check(o->contents);
            if (!empty)
                check(memory.bulk_memmove_user(o->contents, desc, o->length));
        }
        o->handle = host->create_buffer(o->length);
        if (no_copy && x[5])
            o->deallocator = co_await send(f, x[5], "copy");
        co_return co_await instance(f, o);
    }
    if (name.starts_with("newTexture") ||
        name.starts_with("newLinearTexture")) {
        auto o = make_object(Texture);
        auto& t = o->texture;
        t.width = narrow(co_await send(f, desc, "width"));
        t.height = narrow(co_await send(f, desc, "height"));
        t.levels = narrow(co_await send(f, desc, "mipmapLevelCount"));
        o->format = co_await send(f, desc, "pixelFormat");
        t.format = format(o->format).format;
        check((co_await send(f, desc, "textureType")) == 2);
        auto usage = co_await sel(f, "usage");
        if (co_await send(f, desc, "respondsToSelector:", usage))
            t.storage = ((co_await send(f, desc, "usage")) & 2) != 0;
        if (receiver->kind == Buffer) {
            check(t.levels == 1 && t.height && t.width);
            auto pitch = narrow(x[4]);
            auto row = Word(t.width) * format(o->format).size;
            check(
                pitch >= row && x[3] <= receiver->length &&
                Word(pitch) * (t.height - 1) + row <= receiver->length - x[3]);
            t.linear = MetalTexture::Linear { receiver->handle, x[3], pitch };
            o->owner = x[0];
        } else if (name.ends_with("plane:")) {
            check(x[3] && x[4] == 0);
            auto id =
                static_cast<uint32_t>(co_await call(f, fn.surface_id, x[3]));
            auto pages = display->retain_surface_pages(pid, id);
            check(pages && SurfaceStore::valid_shared_argb(*pages));
            auto& m = pages->mapping.metadata;
            check(m.width == t.width && m.height == t.height &&
                  m.pixel_format == surface_pixel_format_bgra);
            auto& ref = surfaces[id];
            o->surface = ref.lock();
            if (!o->surface) {
                auto s = std::make_shared<Surface>();
                s->pages = std::move(*pages);
                s->image = Arm64DisplayResources::create_native_image(renderer,
                    { t.width, t.height }, PerfSurfaceKind::CoreSurface);
                check(bool(s->image));
                ref = o->surface = s;
            }
        }
        o->handle = host->create_texture(
            t, o->surface ? o->surface->image->surface : nullptr);
        if (o->surface)
            o->iosurface = co_await call(f, fn.retain, x[3]);
        co_return co_await instance(f, o);
    }
    if (name.starts_with("newSampler")) {
        MetalSampler s;
        s.linear_min = (co_await send(f, desc, "minFilter")) == 1;
        s.linear_mag = (co_await send(f, desc, "magFilter")) == 1;
        const auto mip = co_await send(f, desc, "mipFilter");
        s.linear_mip = mip == 2;
        s.s = address(co_await send(f, desc, "sAddressMode"));
        s.t = address(co_await send(f, desc, "tAddressMode"));
        co_await send(f, desc, "lodMaxClamp");
        if (mip)
            s.max_lod = std::bit_cast<float>(uint32_t(f.state.v[0][0]));
        auto o = make_object(Sampler);
        o->handle = host->create_sampler(s);
        co_return co_await instance(f, o);
    }
    if (name.starts_with("newDepth")) {
        MetalDepthStencilState s;
        s.depth_compare =
            MetalCompare(co_await send(f, desc, "depthCompareFunction"));
        s.depth_write =
            ((co_await send(f, desc, "isDepthWriteEnabled")) & 255) != 0;
        for (auto face : { &s.front, &s.back }) {
            auto stencil = co_await send(f, desc,
                face == &s.front ? "frontFaceStencil" : "backFaceStencil");
            if (!stencil)
                continue;
            s.stencil_test = true;
            face->compare = MetalCompare(
                co_await send(f, stencil, "stencilCompareFunction"));
            face->fail = MetalStencilOp(
                co_await send(f, stencil, "stencilFailureOperation"));
            face->depth_fail = MetalStencilOp(
                co_await send(f, stencil, "depthFailureOperation"));
            face->pass = MetalStencilOp(
                co_await send(f, stencil, "depthStencilPassOperation"));
            face->read_mask = uint32_t(co_await send(f, stencil, "readMask"));
            face->write_mask = uint32_t(co_await send(f, stencil, "writeMask"));
        }
        auto o = make_object(Depth);
        o->handle = host->create_depth_stencil_state(s);
        co_return co_await instance(f, o);
    }
    if (name == "newFunctionWithName:") {
        auto cstr = co_await send(f, desc, "UTF8String");
        auto o = make_object(Function);
        o->function =
            receiver->library.function(memory.read_c_string(cstr).value());
        o->workgroups = receiver->workgroups;
        co_return co_await instance(f, o);
    }
    if (name.starts_with("newRenderPipeline")) {
        auto o = make_object(RenderState);
        co_await pipeline(f, desc, o);
        co_return co_await instance(f, o);
    }
    if (name.starts_with("newComputePipeline")) {
        auto o = make_object(ComputeState);
        auto kernel = lookup(desc, Function);
        o->workgroups = kernel->workgroups;
        o->function = kernel->function;
        o->handle = host->create_compute_pipeline(
            host->link_compute_pipeline(o->function));
        co_return co_await instance(f, o);
    }
    auto o = make_object(Library);
    if (name.starts_with("newLibraryWithSource")) {
        auto cstr = co_await send(f, desc, "UTF8String");
        auto source = memory.read_c_string(cstr, 16 << 20).value();
        if (source.find("threadgroup") != std::string::npos) {
            auto workgroups = std::make_shared<WorkgroupSource>(source);
            if (!workgroups->bounds.empty()) {
                source = workgroups->source;
                o->workgroups = std::move(workgroups);
            }
        }
        o->library = host->compile_msl(source);
    } else {
        Word data = desc;
        if (name != "newLibraryWithData:error:") {
            auto path = desc;
            if (name == "newDefaultLibrary") {
                auto bundleClass =
                    co_await call(f, fn.get_class, intern("NSBundle"));
                auto bundle = co_await send(f, bundleClass, "mainBundle");
                auto base = co_await string(f, "default");
                auto ext = co_await string(f, "metallib");
                path = co_await send(
                    f, bundle, "pathForResource:ofType:", base, ext);
            }
            check(path);
            auto nsdata = co_await call(f, fn.get_class, intern("NSData"));
            data = co_await send(f, nsdata, "dataWithContentsOfFile:", path);
        }
        check(data);
        Word ptr { }, size { }, mapped { };
        auto length = co_await sel(f, "length");
        if (co_await send(f, data, "respondsToSelector:", length)) {
            size = co_await send(f, data, "length");
            ptr = co_await send(f, data, "bytes");
        } else {
            check(fn.data_size && fn.data_map);
            size = co_await call(f, fn.data_size, data);
            f.state.sp -= 16;
            mapped =
                co_await call(f, fn.data_map, data, f.state.sp, f.state.sp + 8);
            check(mapped && read<Word>(memory, f.state.sp + 8) == size);
            ptr = read<Word>(memory, f.state.sp);
        }
        auto contents = bytes(ptr, size);
        if (mapped)
            co_await call(f, fn.release, mapped);
        o->library = host->parse_metallib(contents);
    }
    co_return co_await instance(f, o);
}

Task Arm64MetalBridge::Impl::pipeline(Frame& f, Word desc, Obj o)
{
    auto vertex = lookup(co_await send(f, desc, "vertexFunction"), Function);
    auto fragment =
        lookup(co_await send(f, desc, "fragmentFunction"), Function);
    auto p = host->link_render_pipeline(vertex->function, fragment->function);
    auto colors = co_await send(f, desc, "colorAttachments");
    auto first = co_await send(f, colors, "objectAtIndexedSubscript:", 0);
    p.alpha_blend = ((co_await send(f, first, "isBlendingEnabled")) & 255) != 0;
    auto& blend = p.blend;
    blend.write_mask = narrow(co_await send(f, first, "writeMask"));
    check(blend.write_mask <= 15);
    if (p.alpha_blend) {
        auto factor = [](Word value) {
            check(value <= Word(MetalBlendFactor::OneMinusBlendAlpha));
            return MetalBlendFactor(value);
        };
        auto operation = [](Word value) {
            check(value <= Word(MetalBlendOp::Max));
            return MetalBlendOp(value);
        };
        blend.source_rgb =
            factor(co_await send(f, first, "sourceRGBBlendFactor"));
        blend.destination_rgb =
            factor(co_await send(f, first, "destinationRGBBlendFactor"));
        blend.source_alpha =
            factor(co_await send(f, first, "sourceAlphaBlendFactor"));
        blend.destination_alpha =
            factor(co_await send(f, first, "destinationAlphaBlendFactor"));
        blend.rgb_op = operation(co_await send(f, first, "rgbBlendOperation"));
        blend.alpha_op =
            operation(co_await send(f, first, "alphaBlendOperation"));
    }
    auto vd = co_await send(f, desc, "vertexDescriptor");
    if (vd) {
        auto attrs = co_await send(f, vd, "attributes");
        auto layouts = co_await send(f, vd, "layouts");
        for (auto& input : p.vertex.inputs) {
            auto a = co_await send(
                f, attrs, "objectAtIndexedSubscript:", input.location);
            auto format = narrow(co_await send(f, a, "format"));
            if (!format)
                continue;
            auto buffer = narrow(co_await send(f, a, "bufferIndex"));
            auto layout =
                co_await send(f, layouts, "objectAtIndexedSubscript:", buffer);
            auto offset = narrow(co_await send(f, a, "offset"));
            auto stride = narrow(co_await send(f, layout, "stride"));
            auto step = co_await send(f, layout, "stepFunction");
            p.attributes.push_back(
                { input.location, buffer, offset, stride, step == 2, format });
        }
    }
    o->handle = host->create_render_pipeline(p);
    co_return 0;
}
}
