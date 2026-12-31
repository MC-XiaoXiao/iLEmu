// SPDX-License-Identifier: MPL-2.0
#include "arm64_metal_internal.hpp"
#include "foundation/dyld_shared_cache.hpp"
#include "foundation/macho.hpp"
#include "foundation/userland_hle64.hpp"
#include <algorithm>
#include <cstring>

namespace ilemu {
using namespace metal_runtime;
namespace {
    constexpr auto page = AddressSpace64::user_page_size;
    constexpr auto rx = MemoryPermission::Read | MemoryPermission::Execute;
    constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
    constexpr uint32_t svc = 0xd4000001U | (Arm64MetalBridge::gateway_svc << 5);
}

std::optional<Arm64MetalBridge::Functions> Arm64MetalBridge::resolve(
    const DyldSharedCache& cache)
{
    auto image = [&](Name suffix) -> std::shared_ptr<const MachOImage64> {
        for (const auto& view : cache.images())
            if (view.path.ends_with(suffix))
                return cache.parse_arm64_image(view.index);
        return { };
    };
    auto metal = image("/Metal.framework/Metal");
    auto objc = image("/libobjc.A.dylib");
    auto io = image("/IOSurface.framework/IOSurface");
    auto dispatch = image("/libdispatch.dylib");
    auto symbol = [](const auto& binary, Name name) -> Word {
        const auto* s = binary ? binary->find_symbol(name) : nullptr;
        return s && s->section ? s->value : 0;
    };
    Functions f { symbol(metal, "_MTLCreateSystemDefaultDevice"),
        symbol(metal, "_MTLCopyDevices"), symbol(objc, "_objc_getClass"),
        symbol(objc, "_objc_getProtocol"),
        symbol(objc, "_objc_allocateClassPair"),
        symbol(objc, "_class_addProtocol"), symbol(objc, "_class_addMethod"),
        symbol(objc, "_objc_registerClassPair"),
        symbol(objc, "_sel_registerName"),
        symbol(objc, "_class_createInstance"), symbol(objc, "_objc_msgSend"),
        symbol(objc, "_objc_msgSendSuper"), symbol(objc, "_objc_retain"),
        symbol(objc, "_objc_release"), symbol(objc, "_object_getClass"),
        symbol(objc, "_protocol_getMethodDescription"),
        symbol(io, "_IOSurfaceGetID"),
        symbol(dispatch, "_dispatch_data_get_size"),
        symbol(dispatch, "_dispatch_data_create_map") };
    if (!f.create_device || !f.get_class || !f.get_protocol ||
        !f.allocate_class || !f.add_protocol || !f.add_method ||
        !f.register_class || !f.register_name || !f.create_instance ||
        !f.send || !f.send_super || !f.retain || !f.release ||
        !f.object_class || !f.surface_id)
        return { };
    // Some Core Animation renderers require the private device protocol,
    // including a pointer to the driver's limits structure. A public Metal
    // device cannot satisfy that ABI. Let those clients select their own
    // fallback while keeping the public API available to applications.
    if (auto ca = image("/QuartzCore.framework/QuartzCore")) {
        const auto bytes = ca->bytes();
        bool priority = false, limits = false;
        for (const auto& segment : ca->segments()) {
            for (const auto& section : segment.sections) {
                if (section.name != "__objc_selrefs" || section.file_offset > bytes.size() ||
                    section.size > bytes.size() - section.file_offset)
                    continue;
                auto refs = bytes.subspan(section.file_offset, section.size);
                while (refs.size() >= sizeof(Word)) {
                    Word address;
                    std::memcpy(&address, refs.data(), sizeof(address));
                    refs = refs.subspan(sizeof(address));
                    const auto name = cache.read_vm_c_string(address);
                    priority |= name == "compilerPropagatesThreadPriority:";
                    limits |= name == "limits";
                    if (priority && limits)
                        break;
                }
            }
        }
        const auto text = std::ranges::find(ca->segments(), "__TEXT", &MachSegment64::name);
        if (priority && limits && text != ca->segments().end() && (text->initial_protection & 4)) {
            f.private_renderer_start = text->vm_address;
            f.private_renderer_size = text->vm_size;
        }
    }
    return f;
}
Arm64MetalBridge::Arm64MetalBridge() = default;
Arm64MetalBridge::~Arm64MetalBridge() = default;
void Arm64MetalBridge::reset() { impl_.reset(); }

bool Arm64MetalBridge::install(UserlandHleRegistry64& api,
    AddressSpace64& memory, Functions f, Word slide,
    std::shared_ptr<GlesRenderer> renderer)
{
    if (impl_)
        return true;
    for (auto* addr :
        { &f.create_device, &f.copy_devices, &f.get_class, &f.get_protocol,
            &f.allocate_class, &f.add_protocol, &f.add_method,
            &f.register_class, &f.register_name, &f.create_instance, &f.send,
            &f.send_super, &f.retain, &f.release, &f.object_class,
            &f.method_description, &f.surface_id, &f.data_size, &f.data_map,
            &f.private_renderer_start }) {
        if (!*addr)
            continue;
        if (*addr > UINT64_MAX - slide)
            return false;
        *addr += slide;
    }
    auto p = std::make_unique<Impl>(memory);
    p->fn = f;
    p->renderer = std::move(renderer);
    std::vector<uint32_t> code(methods().size() + 3, svc);
    if (code.size() * 4 > page)
        return false;
    p->gate = memory.allocate(page, rx, 0, page).value_or(0);
    if (!p->gate)
        return false;
    // Registry handlers are copied by fork. Capture guest addresses only.
    auto route = [&api](Word entry, Word slot) {
        return api.register_function(entry, [slot](UserlandHleCall64& c) {
            if (!c.tail_call_guest_function(slot, { }))
                c.set_return(0);
        });
    };
    if (!memory.copy_in(p->gate, std::as_bytes(std::span(code))) ||
        !memory.mark_verified_code(p->gate, code.size() * 4) ||
        !route(f.create_device, p->gate + 4)) {
        (void)memory.unmap(p->gate, page);
        return false;
    }
    if (f.copy_devices)
        (void)route(f.copy_devices, p->gate + 8);
    impl_ = std::move(p);
    return true;
}
void Arm64MetalBridge::inherit(
    const Arm64MetalBridge& parent, AddressSpace64& memory)
{
    reset();
    if (!parent.impl_)
        return;
    auto& src = *parent.impl_;
    auto& p = *(impl_ = std::make_unique<Impl>(memory));
    p.fn = src.fn;
    p.gate = src.gate;
    p.strings = src.strings;
    p.used = src.used;
    p.names = src.names;
    p.selectors = src.selectors;
    p.classes = src.classes;
    p.registered = src.registered;
    p.nsobject = src.nsobject;
    // The Objective-C classes survive fork. GPU handles and suspended
    // host continuations belong exclusively to the parent.
}
void Arm64MetalBridge::forget_thread(uint32_t id)
{
    if (!impl_)
        return;
    if (!impl_->frames.erase(id))
        return;
    for (auto& [_, obj] : impl_->objects) {
        if (auto& s = obj->submission; s && s->committing_thread == id) {
            s->status = 5;
            s->committing_thread.reset();
        }
    }
    if (impl_->initializing == id)
        impl_->initializing.reset();
}

bool Arm64MetalBridge::dispatch(Arm64State& state, uint32_t thread,
    uint32_t pid, Arm64DisplayResources& display, bool denied)
{
    if (!impl_ || state.pc < impl_->gate + 4)
        return false;
    auto& p = *impl_;
    Word offset = state.pc - 4 - p.gate;
    if (offset % 4 || offset / 4 >= methods().size() + 3)
        return false;
    if (offset == 4 && state.x[30] - p.fn.private_renderer_start < p.fn.private_renderer_size) {
        state.x[0] = 0;
        state.pc = state.x[30];
        return true;
    }
    p.display = &display;
    p.pid = pid;
    p.denied = denied;
    auto& stack = p.frames[thread];
    if (offset) {
        if (offset <= 8 && p.initializing && *p.initializing != thread) {
            // Yield at the gateway until the registering thread publishes all
            // classes.
            state.pc -= 4;
            return true;
        }
        auto& frame = *stack.emplace_back(std::make_unique<Frame>());
        frame.thread = thread;
        frame.original = state;
        frame.root.emplace(p.run(frame, offset / 4));
        frame.next = frame.root->handle;
    } else if (stack.empty()) {
        p.frames.erase(thread);
        return false;
    }
    auto& frame = *stack.back();
    frame.state = state;
    frame.next.resume();
    if (!frame.root->handle.done()) {
        state = frame.state;
        return true;
    }
    state = frame.original;
    state.pc = state.x[30];
    state.x[0] = frame.root->handle.promise().result;
    if (frame.root->handle.promise().error) {
        state.x[0] = 0;
        if (p.initializing == thread && frame.original.pc <= p.gate + 12)
            p.initializing.reset();
    }
    if (frame.retry) {
        state = frame.original;
        state.pc -= 4;
    }
    stack.pop_back();
    if (stack.empty())
        p.frames.erase(thread);
    return true;
}

Word Arm64MetalBridge::Impl::intern(Name name)
{
    if (auto it = names.find(name); it != names.end())
        return it->second;
    check(name.size() < page);
    if (!strings || used + name.size() + 1 > page) {
        strings = memory.allocate(page, rw).value_or(0);
        check(strings != 0);
        used = 0;
    }
    auto address = strings + used;
    check(memory.write(address, std::as_bytes(std::span(name))) &&
          memory.write8(address + name.size(), 0));
    used += name.size() + 1;
    names.emplace(name, address);
    return address;
}
Frame::Guest Arm64MetalBridge::Impl::call(
    Frame& f, Word pc, Word a, Word b, Word c, Word d, Word e)
{
    check(
        pc && !(pc % 4) && memory.accessible(pc, 4, MemoryPermission::Execute),
        "Invalid guest Metal continuation");
    auto& s = f.state;
    s.pc = pc;
    s.x[0] = a;
    s.x[1] = b;
    s.x[2] = c;
    s.x[3] = d;
    s.x[4] = e;
    s.x[30] = gate;
    return { { }, f };
}
Obj Arm64MetalBridge::Impl::lookup(Word id, Kind kind)
{
    auto o = objects.at(id);
    check(o->kind == kind, "Metal object type");
    return o;
}
Obj Arm64MetalBridge::Impl::make_object(Kind kind)
{
    auto o = std::make_shared<Object>(kind);
    o->host = host;
    return o;
}
}
