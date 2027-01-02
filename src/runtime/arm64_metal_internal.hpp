// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "arm64_metal_abi.hpp"
#include "arm64_metal_bridge.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/host_metal.hpp"
#include "kernel/arm64_display_resources.hpp"
#include <coroutine>
#include <map>
#include <set>

namespace ilemu::metal_runtime {
using namespace metal_abi;
enum Kind {
    Device,
    Queue,
    Commands,
    Render,
    Blit,
    Compute,
    Buffer,
    Texture,
    Library,
    Function,
    RenderState,
    ComputeState,
    Sampler,
    Depth,
    Count
};
struct Method {
    Kind kind;
    std::string_view name, types;
};
std::span<const Method> methods();

// A single suspended chain belongs to a guest thread and call depth.
// Transferring to another coroutine never runs the guest CPU. Only a
// return through the RX continuation slot resumes a guest call.
struct Task {
    struct promise_type;
    using Handle = std::coroutine_handle<promise_type>;
    struct promise_type {
        Word result { };
        std::exception_ptr error;
        std::coroutine_handle<> parent = std::noop_coroutine();
        Task get_return_object() { return Task(Handle::from_promise(*this)); }
        std::suspend_always initial_suspend() noexcept { return { }; }
        struct Final : std::suspend_always {
            std::coroutine_handle<> await_suspend(Handle h) noexcept
            {
                return h.promise().parent;
            }
        };
        Final final_suspend() noexcept { return { }; }
        void return_value(Word value) { result = value; }
        void unhandled_exception() { error = std::current_exception(); }
    };
    Handle handle;
    explicit Task(Handle h)
        : handle(h)
    {
    }
    Task(Task&& t) noexcept
        : handle(std::exchange(t.handle, { }))
    {
    }
    ~Task()
    {
        if (handle)
            handle.destroy();
    }
    bool await_ready() const { return false; }
    Handle await_suspend(std::coroutine_handle<> parent)
    {
        handle.promise().parent = parent;
        return handle;
    }
    Word await_resume()
    {
        if (handle.promise().error)
            std::rethrow_exception(handle.promise().error);
        return handle.promise().result;
    }
};

struct Surface : Arm64DisplayResources::ScanoutSource,
                 std::enable_shared_from_this<Surface> {
    SurfaceStore::SharedPages pages;
    std::shared_ptr<Arm64DisplayResources::NativeImage> image;
    std::optional<Word> generation;
    std::weak_ptr<Arm64DisplayResources::DeferredSurface> publication;
    std::shared_ptr<Arm64DisplayResources::NativeImage> prepare_scanout(
        const SurfaceStore&) override;
    bool settle_seed() override;
    void upload();
    void publish(Arm64DisplayResources&);
};
struct Presentation {
    Word drawable, texture;
    std::optional<double> time;
};
struct Submission {
    MetalCommandList list;
    std::set<Word> resources;
    std::vector<Word> scheduled, completed;
    std::vector<Presentation> presentations;
    Word status { }, error { }, active { };
    bool invalid { };
    std::optional<uint32_t> committing_thread;
};
using Lengths = std::array<Word, 31>;
// A dynamic threadgroup argument becomes a local workgroup array in the
// host translator. Only the array bounds vary between dispatches.
struct WorkgroupSource {
    struct Bound {
        size_t position;
        std::string kernel;
        unsigned index, stride;
    };
    std::string source;
    std::vector<Bound> bounds;
    explicit WorkgroupSource(std::string_view msl);
    std::string specialize(std::string_view kernel, const Lengths&) const;
};
struct Encoder {
    MetalDraw draw;
    MetalRenderPass pass;
    MetalDispatch dispatch;
    Lengths threadgroup_lengths { };
    Word compute_state { };
    bool ended { };
};
struct Object {
    explicit Object(Kind k)
        : kind(k)
    {
    }
    ~Object();
    Kind kind;
    std::shared_ptr<HostMetalDevice> host;
    MetalHandle handle { };
    Word owner { }, label { };
    Word submission_queue { }, completion_queue { };
    Word purgeable { 2 };
    AddressSpace64* allocation { };
    Word contents { }, length { }, deallocator { };
    MetalTexture texture;
    Word format { }, iosurface { };
    std::shared_ptr<Surface> surface;
    std::shared_ptr<WorkgroupSource> workgroups;
    std::map<Lengths, MetalHandle> variants;
    MetalHandle specialize(const Lengths&);
    MetalLibrary library;
    MetalFunction function;
    std::unique_ptr<Submission> submission;
    std::unique_ptr<Encoder> encoder;
    void sync(AddressSpace64&, bool upload);
};
using Obj = std::shared_ptr<Object>;
using Name = std::string_view;
struct Frame {
    Arm64State original, state;
    uint32_t thread;
    bool retry { };
    std::optional<Task> root;
    std::coroutine_handle<> next;
    struct Guest : std::suspend_always {
        Frame& frame;
        void await_suspend(std::coroutine_handle<> h) const { frame.next = h; }
        Word await_resume() const { return frame.state.x[0]; }
    };
};
}
namespace ilemu {
struct Arm64MetalBridge::Impl {
    using Word = metal_abi::Word;
    using Task = metal_runtime::Task;
    using Kind = metal_runtime::Kind;
    using Obj = metal_runtime::Obj;
    using Name = metal_runtime::Name;
    using Frame = metal_runtime::Frame;
    using Submission = metal_runtime::Submission;
    explicit Impl(AddressSpace64& m)
        : memory(m)
    {
    }
    AddressSpace64& memory;
    Functions fn;
    Word gate { }, strings { }, used { }, nsobject { }, device { };
    Word limits_address { };
    std::array<Word, metal_runtime::Count> classes { };
    std::map<std::string, Word, std::less<>> names, selectors;
    std::shared_ptr<GlesRenderer> renderer;
    std::shared_ptr<HostMetalDevice> host;
    Arm64DisplayResources* display { };
    Output* output { };
    bool reported_render { };
    uint32_t pid { };
    bool denied { }, registered { };
    std::optional<uint32_t> initializing;
    std::map<Word, Obj> objects;
    std::map<uint32_t, std::weak_ptr<metal_runtime::Surface>> surfaces;
    std::map<uint32_t, std::vector<std::unique_ptr<Frame>>> frames;
    Word intern(Name);
    Frame::Guest call(
        Frame&, Word, Word = 0, Word = 0, Word = 0, Word = 0, Word = 0);
    Task sel(Frame&, Name);
    Task send(Frame&, Word, Name, Word = 0, Word = 0, Word = 0,
        std::optional<double> = { });
    Task string(Frame&, Name);
    Task error(Frame&);
    Task initialize(Frame&);
    Task entry(Frame&, bool);
    Task run(Frame&, size_t);
    Task instance(Frame&, Obj, bool owned = true);
    Task dealloc(Frame&, Word, Obj);
    Task make(Frame&, Name, Obj);
    Task pipeline(Frame&, Word, Obj);
    Task render_pass(Frame&, Word, Obj);
    Task command(Frame&, Name, Obj);
    Task encode(Frame&, Name, Obj);
    Task pin(Frame&, Submission&, Word, Kind);
    Task commit(Frame&, Word, Submission&);
    Task cleanup(Frame&, Submission&);
    Task invoke(Frame&, Word, Word, Word = 0);
    Obj lookup(Word, Kind);
    Obj make_object(Kind);
    std::vector<uint8_t> bytes(Word, Word);
    void transfer(const Arm64State&, Name, metal_runtime::Object&);
};
}
